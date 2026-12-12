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
#include <time.h>
#include <unistd.h>

enum {
    MAX_INVALID_PAYLOADS = 5,
    FRAME_TIMEOUT_MS = 10000,
    SESSION_IDLE_TIMEOUT_MS = 15000,
    ACCEPT_RETRY_MS = 250
};

static volatile sig_atomic_t stop_requested;
static int log_fd = -1;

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

void server_log_error(const char *message)
{
    size_t length = strlen(message);
    if (log_fd != -1) {
        (void)write(log_fd, message, length);
    } else {
        (void)send(STDERR_FILENO, message, length, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return -1;
    }
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void session_queue_message(struct session *session, struct message_header header,
                          const uint8_t *body)
{
    size_t pending = session->queued - session->sent;
    size_t frame_size = PROTOCOL_HEADER_SIZE + (size_t)header.length;
    if (session->closing || session->close_after_reply) {
        return;
    }
    if (frame_size > sizeof session->output - pending) {
        session->closing = true;
        return;
    }
    if (frame_size > sizeof session->output - session->queued) {
        memmove(session->output, session->output + session->sent, pending);
        session->sent = 0;
        session->queued = pending;
    }

    uint8_t *frame = session->output + session->queued;
    protocol_encode_header(frame, &header);
    if (header.length != 0) {
        memcpy(frame + PROTOCOL_HEADER_SIZE, body, header.length);
    }
    session->queued += frame_size;
}

static void close_session(struct pollfd *slot, struct session *session, uint64_t now_ms)
{
    close(slot->fd);
    slot->fd = -1;
    lobby_remove_session(session, now_ms);
    *session = (struct session){0};
}

static void close_failed_sessions(struct pollfd *slots, struct lobby *lobby, uint64_t now_ms)
{
    bool closed;
    do {
        closed = false;
        for (size_t i = 0; i < MAX_SESSIONS; ++i) {
            if (lobby->sessions[i].closing) {
                close_session(&slots[i + 1], &lobby->sessions[i], now_ms);
                closed = true;
            }
        }
    } while (closed);
}

static void mark_failed_sessions(const struct pollfd *slots, nfds_t count,
                                 struct lobby *lobby, int64_t now)
{
    for (size_t i = 1; i < count; ++i) {
        const struct pollfd *slot = &slots[i];
        struct session *session = &lobby->sessions[i - 1];
        if (slot->fd == -1 || session->closing) {
            continue;
        }
        const char *timeout_reason = NULL;
        if (session->frame_deadline_ms != 0 && now >= session->frame_deadline_ms) {
            timeout_reason = "incomplete frame timed out";
        } else if (now >= session->idle_deadline_ms) {
            timeout_reason = "session idle timeout";
        }
        if (timeout_reason != NULL) {
            char message[80];
            snprintf(message, sizeof message, "Closing fd %d: %s\n",
                     slot->fd, timeout_reason);
            server_log_error(message);
            session->closing = true;
        } else if (slot->revents & (POLLERR | POLLNVAL)) {
            session->closing = true;
        } else if (slot->revents & POLLRDHUP) {
            uint8_t byte;
            if (recv(slot->fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
                session->closing = true;
            }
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
        if (!other->closing && strcmp(other->username, username) == 0) {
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

static uint8_t handle_request(struct lobby *lobby, struct session *session,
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

static void queue_pong(struct session *session, uint32_t request_id)
{
    int64_t now = monotonic_ms();
    struct message_header reply = {.request_id = request_id};
    if (now < 0) {
        reply.type = MSG_RESPONSE;
        reply.status = ERR_INTERNAL;
        session_queue_message(session, reply, NULL);
        return;
    }

    uint8_t body[PROTOCOL_HEARTBEAT_BODY_SIZE];
    memcpy(body, session->input + PROTOCOL_HEADER_SIZE, 8);
    protocol_put_u64(body + 8, (uint64_t)now);
    reply.type = MSG_PONG;
    reply.length = sizeof body;
    session_queue_message(session, reply, body);
}

static void process_request(struct lobby *lobby, struct session *session,
                            const struct message_header *header, int64_t now)
{
    struct session *target = NULL;
    struct game_event_batch events = {0};
    uint8_t status = handle_request(lobby, session, header, (uint64_t)now,
                                    &target, &events);
    if (status == ERR_INVALID_PAYLOAD) {
        ++session->consecutive_invalid_payloads;
    } else {
        session->consecutive_invalid_payloads = 0;
    }

    // Client cần nhận kết quả lệnh trước các cập nhật do lệnh đó tạo ra.
    if (status == ERR_SUCCESS && header->type == MSG_ROOM_LIST_REQ) {
        lobby_list_rooms(lobby, session, header->request_id);
    } else if (status == ERR_SUCCESS && header->type == MSG_PING) {
        queue_pong(session, header->request_id);
    } else {
        struct message_header reply = {
            .type = MSG_RESPONSE,
            .request_id = header->request_id,
            .status = status
        };
        session_queue_message(session, reply, NULL);
        if (status == ERR_SUCCESS) {
            lobby_apply_after_response(session, header->type, (uint64_t)now, target);
        }
        if (events.count != 0) {
            lobby_apply_game_result(session->room, &events);
        }
    }
    session->close_after_reply = session->consecutive_invalid_payloads >= MAX_INVALID_PAYLOADS;
}

static bool read_request(int fd, struct lobby *lobby, struct session *session,
                         int64_t now)
{
    struct message_header header;
    size_t target_size = PROTOCOL_HEADER_SIZE;
    bool have_header = session->received >= PROTOCOL_HEADER_SIZE;
    if (have_header) {
        protocol_decode_header(&header, session->input);
        target_size += header.length;
    }

    ssize_t count = recv(fd, session->input + session->received,
                         target_size - session->received, 0);
    if (count <= 0) {
        return count < 0 && (errno == EINTR || errno == EAGAIN ||
                             errno == EWOULDBLOCK);
    }
    if (session->received == 0) {
        session->frame_deadline_ms = now + FRAME_TIMEOUT_MS;
    }
    session->received += (size_t)count;
    if (session->received < PROTOCOL_HEADER_SIZE) {
        return true;
    }

    if (!have_header) {
        protocol_decode_header(&header, session->input);
    }
    if (header.length > PROTOCOL_MAX_BODY) {
        char message[96];
        snprintf(message, sizeof message,
                 "Closing fd %d: frame body length %u exceeds %d bytes\n",
                 fd, (unsigned)header.length, PROTOCOL_MAX_BODY);
        server_log_error(message);
        return false;
    }
    if (session->received < (size_t)PROTOCOL_HEADER_SIZE + header.length) {
        return true;
    }

    session->idle_deadline_ms = now + SESSION_IDLE_TIMEOUT_MS;
    process_request(lobby, session, &header, now);
    session->received = 0;
    session->frame_deadline_ms = 0;
    return true;
}

static bool write_reply(int fd, struct session *session)
{
    ssize_t count = send(fd, session->output + session->sent,
                         session->queued - session->sent, MSG_NOSIGNAL);
    if (count <= 0) {
        return count < 0 && (errno == EINTR || errno == EAGAIN ||
                             errno == EWOULDBLOCK);
    }
    session->sent += (size_t)count;
    if (session->sent == session->queued) {
        session->sent = 0;
        session->queued = 0;
        return !session->close_after_reply;
    }
    return true;
}

static void service_session(const struct pollfd *slot, struct lobby *lobby,
                            struct session *session, int64_t now)
{
    if (slot->fd == -1 || session->closing) {
        return;
    }

    short events = slot->revents;
    if (session->queued != 0 && (events & POLLOUT)) {
        session->closing = !write_reply(slot->fd, session);
    } else if (session->queued == 0 && (events & POLLIN)) {
        if (!read_request(slot->fd, lobby, session, now)) {
            session->closing = true;
        }
    } else if (events & POLLHUP) {
        session->closing = true;
    }
}

static void service_ready_sessions(struct pollfd *slots, nfds_t count,
                                   struct lobby *lobby, int64_t now)
{
    for (size_t i = 1; i < count; ++i) {
        if (slots[i].fd == -1 || slots[i].revents == 0) {
            continue;
        }
        service_session(&slots[i], lobby, &lobby->sessions[i - 1], now);
        // Một thông báo có thể làm đầy bộ đệm của phiên khác trong cùng phòng.
        close_failed_sessions(slots, lobby, (uint64_t)now);
    }
}

enum accept_result {
    ACCEPT_KEEP_LISTENING,
    ACCEPT_RETRY_LATER
};

static enum accept_result accept_session(int listener, struct pollfd *slots,
                                         struct lobby *lobby, int64_t now)
{
    int client = accept(listener, NULL, NULL);
    if (client == -1) {
        if (errno == EMFILE || errno == ENFILE ||
            errno == ENOBUFS || errno == ENOMEM) {
            return ACCEPT_RETRY_LATER;
        }
        return ACCEPT_KEEP_LISTENING;
    }
    if (set_nonblocking(client) == 0) {
        for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
            if (slots[i].fd == -1) {
                slots[i].fd = client;
                lobby->sessions[i - 1].idle_deadline_ms = now + SESSION_IDLE_TIMEOUT_MS;
                return ACCEPT_KEEP_LISTENING;
            }
        }
    }
    close(client);
    return ACCEPT_KEEP_LISTENING;
}

static nfds_t prepare_poll(struct pollfd *slots, const struct lobby *lobby,
                           int64_t now, int *timeout_ms)
{
    // Thời gian chờ có thể đã bị giới hạn bởi lần thử nhận kết nối mới.
    nfds_t slot_count = 1;
    for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
        if (slots[i].fd == -1) {
            continue;
        }
        slot_count = i + 1;
        const struct session *session = &lobby->sessions[i - 1];
        slots[i].events = session->queued != 0 ? POLLOUT : POLLIN | POLLRDHUP;
        int64_t deadline = session->idle_deadline_ms;
        if (session->frame_deadline_ms != 0 && session->frame_deadline_ms < deadline) {
            deadline = session->frame_deadline_ms;
        }
        int64_t remaining = deadline - now;
        if (remaining <= 0) {
            *timeout_ms = 0;
        } else if (*timeout_ms == -1 || remaining < *timeout_ms) {
            *timeout_ms = (int)remaining;
        }
    }

    uint64_t game_deadline = lobby_next_game_deadline(lobby);
    if (game_deadline != UINT64_MAX) {
        uint64_t remaining = game_deadline > (uint64_t)now
            ? game_deadline - (uint64_t)now : 0;
        int game_timeout_ms = remaining > INT_MAX ? INT_MAX : (int)remaining;
        if (*timeout_ms < 0 || game_timeout_ms < *timeout_ms) {
            *timeout_ms = game_timeout_ms;
        }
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
    // Mở lại stderr để bật O_NONBLOCK riêng cho đường ghi log.
    log_fd = open("/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_APPEND | O_CLOEXEC);
    printf("Listening on %s:%d\n", bind_ip, WEREWOLF_PORT);
    fflush(stdout);

    int64_t accept_retry_at = 0;
    while (!stop_requested) {
        int64_t now = monotonic_ms();
        if (now < 0) {
            perror("clock_gettime");
            break;
        }
        int timeout_ms = -1;
        slots[0].fd = listener;
        if (now < accept_retry_at) {
            slots[0].fd = -1;
            timeout_ms = (int)(accept_retry_at - now);
        }
        nfds_t slot_count = prepare_poll(slots, &lobby, now, &timeout_ms);
        struct timespec wait_time = {
            .tv_sec = timeout_ms < 0 ? 0 : timeout_ms / 1000,
            .tv_nsec = timeout_ms < 0 ? 0 : (timeout_ms % 1000) * 1000000L
        };
        // Bỏ chặn tín hiệu cùng lúc bắt đầu chờ, tránh bỏ lỡ tín hiệu dừng.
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
        now = monotonic_ms();
        if (now < 0) {
            perror("clock_gettime");
            break;
        }
        // Gom các phiên đã lỗi trong lượt poll trước khi xử lý yêu cầu.
        mark_failed_sessions(slots, slot_count, &lobby, now);
        close_failed_sessions(slots, &lobby, (uint64_t)now);
        service_ready_sessions(slots, slot_count, &lobby, now);
        lobby_handle_game_timeouts(&lobby, (uint64_t)now);
        close_failed_sessions(slots, &lobby, (uint64_t)now);
        if (slots[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fputs("Listening socket failed\n", stderr);
            break;
        }
        if ((slots[0].revents & POLLIN) &&
            accept_session(listener, slots, &lobby, now) == ACCEPT_RETRY_LATER) {
            accept_retry_at = now + ACCEPT_RETRY_MS;
        }
    }

    for (size_t i = 1; i <= MAX_SESSIONS; ++i) {
        if (slots[i].fd != -1) {
            close(slots[i].fd);
        }
    }
    if (log_fd != -1) {
        close(log_fd);
        log_fd = -1;
    }
    return stop_requested ? 0 : -1;
}
