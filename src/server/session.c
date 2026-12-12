#define _GNU_SOURCE

#include "net_config.h"
#include "server/session.h"
#include "server/lobby.h"
#include "protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    MAX_INVALID_PAYLOADS = 5,
    FRAME_TIMEOUT_MS = 10000,
    SESSION_IDLE_TIMEOUT_MS = 15000,
    ACCEPT_RETRY_MS = 250
};

static volatile sig_atomic_t stop_requested;
static int error_log_fd = -1;
static bool log_to_socket;

static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int prepare_signals(sigset_t *wait_mask)
{
    sigset_t stop_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &stop_signals, wait_mask) == -1) {
        return -1;
    }
    sigdelset(wait_mask, SIGINT);
    sigdelset(wait_mask, SIGTERM);

    struct sigaction action = {.sa_handler = request_stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        return -1;
    }
    action.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &action, NULL);
}

static void init_error_log(void)
{
    // Mở lại stderr để chỉ bật O_NONBLOCK cho phần ghi log.
    error_log_fd = open("/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_APPEND | O_CLOEXEC);
    if (error_log_fd != -1) {
        return;
    }

    struct stat info;
    if (fstat(STDERR_FILENO, &info) == -1) {
        return;
    }
    int flags = fcntl(STDERR_FILENO, F_GETFL);
    log_to_socket = S_ISSOCK(info.st_mode);
    if (log_to_socket || S_ISREG(info.st_mode) || (flags != -1 && (flags & O_NONBLOCK))) {
        error_log_fd = STDERR_FILENO;
    }
}

void server_log_error(const char *message)
{
    if (log_to_socket) {
        (void)send(error_log_fd, message, strlen(message), MSG_DONTWAIT | MSG_NOSIGNAL);
    } else if (error_log_fd != -1) {
        (void)write(error_log_fd, message, strlen(message));
    }
}

static bool get_time_ms(uint64_t *now_ms)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return false;
    }
    *now_ms = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    return true;
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void session_queue_message(struct session *session, struct message_header header,
                          const uint8_t *body)
{
    size_t pending = session->output_size - session->output_offset;
    size_t frame_size = PROTOCOL_HEADER_SIZE + (size_t)header.length;
    if (session->closing || session->close_after_reply) {
        return;
    }
    if (frame_size > sizeof session->output - pending) {
        session->closing = true;
        return;
    }
    if (frame_size > sizeof session->output - session->output_size) {
        memmove(session->output, session->output + session->output_offset, pending);
        session->output_offset = 0;
        session->output_size = pending;
    }

    uint8_t *frame = session->output + session->output_size;
    protocol_encode_header(frame, &header);
    if (header.length != 0) {
        memcpy(frame + PROTOCOL_HEADER_SIZE, body, header.length);
    }
    session->output_size += frame_size;
}

static void close_session(struct pollfd *slot, struct session *session, uint64_t now_ms)
{
    close(slot->fd);
    slot->fd = -1;
    lobby_remove_session(session, now_ms);
    *session = (struct session){0};
}

static void cleanup_sessions(struct pollfd *slots, struct lobby *lobby, uint64_t now_ms)
{
    // Thông báo rời phòng có thể làm đầy bộ đệm của một phiên đã duyệt qua.
    bool closed;
    do {
        closed = false;
        for (size_t i = 0; i < MAX_SESSIONS; ++i) {
            struct session *session = &lobby->sessions[i];
            if (session->closing) {
                close_session(&slots[i + 1], session, now_ms);
                closed = true;
            } else if (session->close_after_reply && session->room != NULL) {
                // Người chơi rời phòng ngay cả khi socket còn phản hồi chưa gửi hết.
                lobby_remove_session(session, now_ms);
                closed = true;
            }
        }
    } while (closed);
}

static uint64_t session_deadline_ms(const struct session *session)
{
    if (session->frame_deadline_ms != 0 && session->frame_deadline_ms < session->idle_deadline_ms) {
        return session->frame_deadline_ms;
    }
    return session->idle_deadline_ms;
}

static void mark_timed_out(struct session *session, int fd)
{
    const char *reason = session_deadline_ms(session) == session->frame_deadline_ms
        ? "incomplete frame timed out" : "session idle timeout";
    char message[80];
    snprintf(message, sizeof message, "Closing fd %d: %s\n", fd, reason);
    server_log_error(message);
    session->closing = true;
}

static void finish_input(struct session *session)
{
    session->frame_deadline_ms = 0;
    if (session->output_size == 0) {
        session->closing = true;
    } else {
        session->close_after_reply = true;
    }
}

static void mark_failed_sessions(const struct pollfd *slots, nfds_t count,
                                 struct lobby *lobby, uint64_t now_ms)
{
    for (size_t i = 1; i < count; ++i) {
        const struct pollfd *slot = &slots[i];
        struct session *session = &lobby->sessions[i - 1];
        if (slot->fd == -1 || session->closing) {
            continue;
        }
        if (session_deadline_ms(session) <= now_ms) {
            mark_timed_out(session, slot->fd);
        } else if (slot->revents & (POLLERR | POLLNVAL)) {
            session->closing = true;
        } else if (slot->revents & (POLLHUP | POLLRDHUP)) {
            session->peer_shutdown = true;
            // Dù client đã ngừng gửi, vẫn có thể còn dữ liệu chưa đọc trong socket.
            uint8_t byte;
            if (recv(slot->fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
                if (slot->revents & POLLHUP) {
                    session->closing = true;
                } else {
                    finish_input(session);
                }
            }
        }
    }
}

static void mark_sessions_expired_before_phase(const struct pollfd *slots, nfds_t count,
                                               struct lobby *lobby, uint64_t now_ms)
{
    // Nếu phiên hết hạn đúng lúc hết giờ bỏ phiếu, phiếu của người chơi vẫn được tính.
    for (size_t i = 1; i < count; ++i) {
        struct session *session = &lobby->sessions[i - 1];
        if (slots[i].fd == -1 || session->room == NULL) {
            continue;
        }
        uint64_t phase_end_ms = game_next_deadline_ms(&session->room->game);
        if (phase_end_ms <= now_ms && session_deadline_ms(session) < phase_end_ms) {
            mark_timed_out(session, slots[i].fd);
        }
    }
}

static uint8_t login(struct lobby *lobby, struct session *session,
                     const uint8_t *body, size_t length)
{
    if (length == 0 || length > PROTOCOL_MAX_USERNAME ||
        memchr(body, '\0', length) != NULL) {
        return ERR_INVALID_PAYLOAD;
    }
    if (session->id != 0) {
        return ERR_UNAUTHORIZED;
    }

    char username[PROTOCOL_MAX_USERNAME + 1] = {0};
    memcpy(username, body, length);
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        const struct session *other = &lobby->sessions[i];
        if (!other->closing && !other->close_after_reply && strcmp(other->username, username) == 0) {
            return ERR_USERNAME_EXIST;
        }
    }
    if (lobby->next_session_id == 0) {
        return ERR_INTERNAL;
    }
    session->id = lobby->next_session_id++;
    memcpy(session->username, username, sizeof username);
    return ERR_SUCCESS;
}

static uint8_t dispatch_request(struct lobby *lobby, struct session *session,
                              const struct message_header *header,
                              uint64_t now_ms, struct session **target,
                              struct game_event_batch *events)
{
    const uint8_t *body = session->input + PROTOCOL_HEADER_SIZE;
    if (header->status != 0 || header->request_id == 0) {
        return ERR_INVALID_PAYLOAD;
    }
    if (header->type == MSG_LOGIN_REQ) {
        return login(lobby, session, body, header->length);
    }
    if (header->type == MSG_PING) {
        if (header->length != PROTOCOL_HEARTBEAT_BODY_SIZE ||
            protocol_get_u64(body + 8) != 0) {
            return ERR_INVALID_PAYLOAD;
        }
        return session->id == 0 ? ERR_UNAUTHENTICATED : ERR_SUCCESS;
    }

    return lobby_handle_request(lobby, session, header, now_ms, target, events);
}

static void queue_response(struct session *session, uint32_t request_id, uint8_t status)
{
    struct message_header reply = {
        .type = MSG_RESPONSE,
        .request_id = request_id,
        .status = status
    };
    session_queue_message(session, reply, NULL);
}

static void queue_pong(struct session *session, uint32_t request_id)
{
    uint64_t now_ms;
    struct message_header reply = {.request_id = request_id};
    if (!get_time_ms(&now_ms)) {
        queue_response(session, request_id, ERR_INTERNAL);
        return;
    }

    uint8_t body[PROTOCOL_HEARTBEAT_BODY_SIZE];
    memcpy(body, session->input + PROTOCOL_HEADER_SIZE, 8);
    protocol_put_u64(body + 8, now_ms);
    reply.type = MSG_PONG;
    reply.length = sizeof body;
    session_queue_message(session, reply, body);
}

static void process_request(struct lobby *lobby, struct session *session,
                            const struct message_header *header, uint64_t now_ms)
{
    struct session *target = NULL;
    struct game_event_batch events = {0};
    uint8_t status = dispatch_request(lobby, session, header, now_ms,
                                      &target, &events);
    if (status == ERR_INVALID_PAYLOAD) {
        ++session->consecutive_invalid_payloads;
    } else {
        session->consecutive_invalid_payloads = 0;
    }

    // Client cần nhận phản hồi trước các thông báo do chính lệnh đó tạo ra.
    if (status == ERR_SUCCESS && header->type == MSG_ROOM_LIST_REQ) {
        lobby_list_rooms(lobby, session, header->request_id);
    } else if (status == ERR_SUCCESS && header->type == MSG_PING) {
        queue_pong(session, header->request_id);
    } else {
        queue_response(session, header->request_id, status);
        if (status == ERR_SUCCESS) {
            lobby_apply_after_response(session, header->type, now_ms, target);
        }
        // Lệnh đến muộn có thể bị từ chối nhưng vẫn làm pha hiện tại kết thúc.
        if (events.count != 0) {
            lobby_apply_game_result(session->room, &events);
        }
    }
    session->close_after_reply = session->consecutive_invalid_payloads >= MAX_INVALID_PAYLOADS;
}

// Trả về true khi đọc thêm được dữ liệu, kể cả khi chưa đủ một khung.
static bool read_frame(int fd, struct lobby *lobby, struct session *session,
                       uint64_t now_ms)
{
    struct message_header header;
    // Chỉ đọc phần còn thiếu để không lấy sang khung tiếp theo.
    size_t target_size = PROTOCOL_HEADER_SIZE;
    bool header_complete = session->input_size >= PROTOCOL_HEADER_SIZE;
    if (header_complete) {
        protocol_decode_header(&header, session->input);
        target_size += header.length;
    }

    ssize_t count = recv(fd, session->input + session->input_size,
                         target_size - session->input_size, 0);
    if (count == 0) {
        finish_input(session);
        return false;
    }
    if (count < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            session->closing = true;
        }
        return false;
    }
    if (session->input_size == 0) {
        session->frame_deadline_ms = now_ms + FRAME_TIMEOUT_MS;
    }
    session->input_size += (size_t)count;
    if (session->input_size < PROTOCOL_HEADER_SIZE) {
        return true;
    }

    if (!header_complete) {
        protocol_decode_header(&header, session->input);
    }
    if (header.length > PROTOCOL_MAX_BODY) {
        char message[96];
        snprintf(message, sizeof message,
                 "Closing fd %d: frame body length %u exceeds %d bytes\n",
                 fd, (unsigned)header.length, PROTOCOL_MAX_BODY);
        server_log_error(message);
        session->closing = true;
        return false;
    }
    if (session->input_size < (size_t)PROTOCOL_HEADER_SIZE + header.length) {
        return true;
    }

    session->idle_deadline_ms = now_ms + SESSION_IDLE_TIMEOUT_MS;
    process_request(lobby, session, &header, now_ms);
    session->input_size = 0;
    session->frame_deadline_ms = 0;
    return true;
}

static bool write_pending(int fd, struct session *session)
{
    ssize_t count = send(fd, session->output + session->output_offset,
                         session->output_size - session->output_offset, MSG_NOSIGNAL);
    if (count <= 0) {
        return count < 0 && (errno == EINTR || errno == EAGAIN ||
                             errno == EWOULDBLOCK);
    }
    session->output_offset += (size_t)count;
    if (session->output_offset == session->output_size) {
        session->output_offset = 0;
        session->output_size = 0;
        return !session->close_after_reply;
    }
    return true;
}

static bool can_read_frame(const struct session *session)
{
    size_t pending = session->output_size - session->output_offset;
    // Chừa đủ chỗ cho phản hồi lớn nhất trước khi nhận lệnh tiếp theo.
    return !session->closing && !session->close_after_reply &&
           pending <= sizeof session->output - PROTOCOL_MAX_FRAME;
}

static void read_last_frames(const struct pollfd *slot, struct lobby *lobby,
                             struct session *session, uint64_t now_ms)
{
    while (!session->closing && !session->close_after_reply) {
        if (slot->revents & POLLHUP) {
            // Client đã đóng hẳn kết nối nên không cần giữ phản hồi cho các lệnh cuối.
            session->output_size = 0;
            session->output_offset = 0;
        } else if (!can_read_frame(session)) {
            break;
        }
        if (!read_frame(slot->fd, lobby, session, now_ms)) {
            break;
        }
    }
}

static void process_deadlines_and_disconnects(struct pollfd *slots, nfds_t count,
                                              struct lobby *lobby, uint64_t now_ms)
{
    if (lobby_next_game_deadline(lobby) <= now_ms) {
        mark_sessions_expired_before_phase(slots, count, lobby, now_ms);
        cleanup_sessions(slots, lobby, now_ms);
        lobby_handle_game_timeouts(lobby, now_ms);
    }
    mark_failed_sessions(slots, count, lobby, now_ms);

    // Đọc nốt dữ liệu trước FIN rồi gỡ cả nhóm để không xét thắng giữa hai lần ngắt.
    for (size_t i = 1; i < count; ++i) {
        struct session *session = &lobby->sessions[i - 1];
        if (slots[i].fd != -1 && session->peer_shutdown && slots[i].revents != 0) {
            read_last_frames(&slots[i], lobby, session, now_ms);
        }
    }
    cleanup_sessions(slots, lobby, now_ms);
}

static void service_ready_sessions(struct pollfd *slots, nfds_t count,
                                   struct lobby *lobby, uint64_t now_ms)
{
    for (size_t i = 1; i < count; ++i) {
        const struct pollfd *slot = &slots[i];
        if (slot->fd == -1 || slot->revents == 0) {
            continue;
        }
        struct session *session = &lobby->sessions[i - 1];
        if (session->output_size != 0 && (slot->revents & POLLOUT)) {
            session->closing = !write_pending(slot->fd, session);
        }
        if (!session->peer_shutdown && (slot->revents & POLLIN) && can_read_frame(session)) {
            read_frame(slot->fd, lobby, session, now_ms);
        }
        // Thông báo từ lệnh này có thể làm đầy bộ đệm của người khác trong phòng.
        cleanup_sessions(slots, lobby, now_ms);
    }
}

enum accept_result {
    ACCEPT_KEEP_LISTENING,
    ACCEPT_RETRY_LATER
};

static enum accept_result accept_session(int listener, struct pollfd *slots,
                                         struct lobby *lobby, uint64_t now_ms)
{
    int client_fd = accept(listener, NULL, NULL);
    if (client_fd == -1) {
        if (errno == EMFILE || errno == ENFILE ||
            errno == ENOBUFS || errno == ENOMEM) {
            return ACCEPT_RETRY_LATER;
        }
        return ACCEPT_KEEP_LISTENING;
    }
    if (set_nonblocking(client_fd) == 0) {
        for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
            if (slots[i].fd == -1) {
                slots[i].fd = client_fd;
                lobby->sessions[i - 1].idle_deadline_ms = now_ms + SESSION_IDLE_TIMEOUT_MS;
                return ACCEPT_KEEP_LISTENING;
            }
        }
    }
    close(client_fd);
    return ACCEPT_KEEP_LISTENING;
}

static nfds_t prepare_poll(struct pollfd *slots, const struct lobby *lobby,
                           uint64_t now_ms, uint64_t accept_retry_at_ms, int *timeout_ms)
{
    uint64_t next_deadline_ms = lobby_next_game_deadline(lobby);
    if (accept_retry_at_ms > now_ms && accept_retry_at_ms < next_deadline_ms) {
        next_deadline_ms = accept_retry_at_ms;
    }
    nfds_t slot_count = 1;
    for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
        if (slots[i].fd == -1) {
            continue;
        }
        slot_count = i + 1;
        const struct session *session = &lobby->sessions[i - 1];
        slots[i].events = can_read_frame(session) ? POLLIN : 0;
        if (!session->peer_shutdown && !session->close_after_reply) {
            slots[i].events |= POLLRDHUP;
        }
        if (session->output_size != 0) {
            slots[i].events |= POLLOUT;
        }
        uint64_t deadline = session_deadline_ms(session);
        if (deadline < next_deadline_ms) {
            next_deadline_ms = deadline;
        }
    }
    *timeout_ms = -1;
    if (next_deadline_ms != UINT64_MAX) {
        uint64_t remaining_ms = next_deadline_ms > now_ms ? next_deadline_ms - now_ms : 0;
        *timeout_ms = remaining_ms > INT_MAX ? INT_MAX : (int)remaining_ms;
    }
    return slot_count;
}

int serve_sessions(int listener, const char *bind_ip, bool debug_enabled)
{
    struct pollfd slots[MAX_SESSIONS + 1] = {{.fd = listener, .events = POLLIN}};
    struct lobby lobby = {.next_session_id = 1, .next_room_id = 1,
                          .debug_enabled = debug_enabled};
    for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
        slots[i].fd = -1;
    }
    if (set_nonblocking(listener) == -1) {
        perror("fcntl");
        return -1;
    }
    sigset_t wait_mask;
    if (prepare_signals(&wait_mask) == -1) {
        perror("signal setup");
        return -1;
    }
    init_error_log();
    printf("Listening on %s:%d\n", bind_ip, WEREWOLF_PORT);
    fflush(stdout);

    uint64_t accept_retry_at_ms = 0;
    while (!stop_requested) {
        uint64_t now_ms;
        if (!get_time_ms(&now_ms)) {
            perror("clock_gettime");
            break;
        }
        int timeout_ms;
        slots[0].fd = now_ms < accept_retry_at_ms ? -1 : listener;
        nfds_t slot_count = prepare_poll(slots, &lobby, now_ms, accept_retry_at_ms, &timeout_ms);
        struct timespec wait_time = {
            .tv_sec = timeout_ms < 0 ? 0 : timeout_ms / 1000,
            .tv_nsec = timeout_ms < 0 ? 0 : (timeout_ms % 1000) * 1000000L
        };
        // Bỏ chặn tín hiệu ngay khi bắt đầu chờ để không bỏ lỡ lệnh dừng server.
        int ready = ppoll(slots, slot_count, timeout_ms < 0 ? NULL : &wait_time, &wait_mask);
        if (stop_requested) {
            break;
        }
        if (ready == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("ppoll");
            break;
        }
        if (!get_time_ms(&now_ms)) {
            perror("clock_gettime");
            break;
        }
        // Xử lý các kết nối đã đóng trước để lệnh mới dùng đúng danh sách người chơi.
        process_deadlines_and_disconnects(slots, slot_count, &lobby, now_ms);
        service_ready_sessions(slots, slot_count, &lobby, now_ms);
        if (slots[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fputs("Listening socket failed\n", stderr);
            break;
        }
        if ((slots[0].revents & POLLIN) &&
            accept_session(listener, slots, &lobby, now_ms) == ACCEPT_RETRY_LATER) {
            accept_retry_at_ms = now_ms + ACCEPT_RETRY_MS;
        }
    }

    for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
        if (slots[i].fd != -1) {
            close(slots[i].fd);
        }
    }
    if (error_log_fd != -1 && error_log_fd != STDERR_FILENO) {
        close(error_log_fd);
    }
    error_log_fd = -1;
    log_to_socket = false;
    return stop_requested ? 0 : -1;
}
