#include "server/lobby.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>

static void log_game_error(const struct room *room, const char *operation,
                           enum game_result result)
{
    char message[96];
    snprintf(message, sizeof message, "Room %" PRIu32 ": game %s failed (0x%02X)\n",
             room->id, operation, (unsigned)result);
    server_log_error(message);
}

// Thành viên đầu tiên trong danh sách luôn là chủ phòng.
static void broadcast_room_update(const struct room *room)
{
    uint8_t body[9 + PROTOCOL_MAX_PLAYERS * (5 + PROTOCOL_MAX_NAME) + 6];
    protocol_put_u32(body, room->id);
    protocol_put_u32(body + 4, room->members[0]->id);
    body[8] = room->count;
    size_t length = 9;
    for (size_t i = 0; i < room->count; ++i) {
        const struct session *member = room->members[i];
        // Nếu có người sắp rời, đợi cập nhật xong danh sách rồi mới báo cho cả phòng.
        if (member->closing) {
            return;
        }
        protocol_put_u32(body + length, member->id);
        length += 4;
        length += protocol_put_name(body + length, member->username);
    }
    if (room->times.night_sec != 0) {
        protocol_put_u16(body + length, room->times.night_sec);
        protocol_put_u16(body + length + 2, room->times.discuss_sec);
        protocol_put_u16(body + length + 4, room->times.vote_sec);
        length += 6;
    }
    struct message_header header = {
        .type = MSG_ROOM_UPDATE,
        .length = (uint16_t)length
    };
    for (size_t i = 0; i < room->count; ++i) {
        session_queue_message(room->members[i], header, body);
    }
}

void lobby_remove_session(struct session *session, uint64_t now_ms)
{
    struct room *room = session->room;
    if (room == NULL) {
        return;
    }

    uint32_t departing_ids[PROTOCOL_MAX_PLAYERS];
    size_t departing_count = 0;
    size_t remaining_count = 0;
    // Khi chủ phòng rời đi, người vào sớm nhất trong số còn lại sẽ làm chủ phòng.
    for (size_t i = 0; i < room->count; ++i) {
        struct session *member = room->members[i];
        // Lệnh LEAVE có thể đến trước khi server đọc hết dữ liệu của người cùng ngắt kết nối.
        bool leaving_game = room->game.initialized && member->peer_shutdown;
        if (member != session && !leaving_game && !member->closing && !member->close_after_reply) {
            room->members[remaining_count++] = member;
            continue;
        }
        member->room = NULL;
        if (room->game.initialized && game_find_player(&room->game, member->id) != NULL) {
            departing_ids[departing_count++] = member->id;
        }
    }
    for (size_t i = remaining_count; i < room->count; ++i) {
        room->members[i] = NULL;
    }
    room->count = (uint8_t)remaining_count;
    if (room->count != 0) {
        broadcast_room_update(room);
    }

    if (departing_count != 0) {
        struct game_event_batch events = {0};
        enum game_result result = game_handle_players_left(
            &room->game, departing_ids, departing_count, now_ms, &events);
        if (result != GAME_RESULT_OK) {
            log_game_error(room, "player departure", result);
        } else if (room->count != 0) {
            lobby_apply_game_result(room, &events);
        }
    }
    if (room->count == 0) {
        *room = (struct room){0};
    }
}

void lobby_list_rooms(const struct lobby *lobby, struct session *session,
                       uint32_t request_id)
{
    enum { MAX_LIST_BYTES = 2 + MAX_SESSIONS * (7 + PROTOCOL_MAX_NAME) };
    _Static_assert(MAX_LIST_BYTES <= (int)PROTOCOL_MAX_BODY, "Room list exceeds one frame");
    uint8_t body[MAX_LIST_BYTES];
    size_t length = 2;
    uint16_t count = 0;
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        const struct room *room = &lobby->rooms[i];
        if (room->id == 0) {
            continue;
        }
        ++count;
        protocol_put_u32(body + length, room->id);
        length += 4;
        length += protocol_put_name(body + length, room->name);
        body[length++] = room->count;
        body[length++] = room->capacity;
    }
    protocol_put_u16(body, count);
    struct message_header header = {
        .type = MSG_ROOM_LIST_RESP,
        .length = (uint16_t)length,
        .request_id = request_id
    };
    session_queue_message(session, header, body);
}

static uint8_t create_room(struct lobby *lobby, struct session *session,
                           const char *name, uint8_t capacity)
{
    if (lobby->next_room_id == 0) {
        return ERR_INTERNAL;
    }
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        struct room *room = &lobby->rooms[i];
        if (room->id == 0) {
            room->id = lobby->next_room_id++;
            strcpy(room->name, name);
            room->capacity = capacity;
            room->count = 1;
            room->members[0] = session;
            session->room = room;
            return ERR_SUCCESS;
        }
    }
    return ERR_INTERNAL;
}

static uint8_t join_room(struct lobby *lobby, struct session *session,
                         uint32_t room_id)
{
    if (room_id == 0) {
        return ERR_ROOM_NOT_FOUND;
    }
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        struct room *room = &lobby->rooms[i];
        if (room->id != room_id) {
            continue;
        }
        if (room->game.initialized) {
            return ERR_GAME_RUNNING;
        }
        if (room->count == room->capacity) {
            return ERR_ROOM_FULL;
        }
        room->members[room->count++] = session;
        session->room = room;
        return ERR_SUCCESS;
    }
    return ERR_ROOM_NOT_FOUND;
}

static struct session *find_invitee(struct lobby *lobby, const char *name)
{
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        struct session *candidate = &lobby->sessions[i];
        if (candidate->id != 0 && candidate->room == NULL &&
            !candidate->closing && !candidate->close_after_reply &&
            strcmp(candidate->username, name) == 0) {
            return candidate;
        }
    }
    return NULL;
}

static struct session *find_kick_target(const struct room *room, uint32_t id)
{
    // Bỏ qua chủ phòng ở vị trí 0 vì chủ phòng không thể tự loại mình.
    for (size_t i = 1; i < room->count; ++i) {
        struct session *candidate = room->members[i];
        if (candidate->id == id && !candidate->closing &&
            !candidate->close_after_reply) {
            return candidate;
        }
    }
    return NULL;
}

static uint8_t start_game(struct room *room, uint64_t now_ms,
                          struct game_event_batch *events)
{
    uint32_t player_ids[PROTOCOL_MAX_PLAYERS];
    size_t count = 0;
    for (size_t i = 0; i < room->count; ++i) {
        const struct session *member = room->members[i];
        if (!member->peer_shutdown && !member->closing && !member->close_after_reply) {
            player_ids[count++] = member->id;
        }
    }
    if (count < PROTOCOL_MIN_PLAYERS) {
        return ERR_NOT_ENOUGH_PLAYERS;
    }

    uint64_t seed;
    if (getrandom(&seed, sizeof seed, GRND_NONBLOCK) != sizeof seed) {
        return ERR_INTERNAL;
    }
    struct game_start_input input = {
        .player_ids = player_ids,
        .player_count = count,
        .now_ms = now_ms,
        .random_seed = seed == 0 ? 1 : seed,
        .times = room->times
    };
    return game_init(&room->game, &input, events);
}

static void handle_room_timeout(struct room *room, uint64_t now_ms)
{
    if (game_next_deadline_ms(&room->game) <= now_ms) {
        struct game_event_batch events = {0};
        enum game_result result = game_handle_timeout(&room->game, now_ms, &events);
        if (result == GAME_RESULT_OK) {
            lobby_apply_game_result(room, &events);
        } else {
            log_game_error(room, "timeout", result);
        }
    }
}

static uint8_t handle_room_selection(struct lobby *lobby, struct session *session,
                                     const struct message_header *header)
{
    const uint8_t *body = session->input + PROTOCOL_HEADER_SIZE;
    char name[PROTOCOL_MAX_NAME + 1];
    uint8_t capacity = 0;
    if (header->type == MSG_CREATE_ROOM_REQ) {
        size_t offset = 0;
        if (!protocol_get_name(body, header->length, &offset, name) ||
            offset + 1 != header->length) {
            return ERR_INVALID_PAYLOAD;
        }
        capacity = body[offset];
        if (capacity < PROTOCOL_MIN_PLAYERS || capacity > PROTOCOL_MAX_PLAYERS) {
            return ERR_INVALID_PAYLOAD;
        }
    } else {
        size_t expected_length = header->type == MSG_JOIN_ROOM_REQ ? 4 : 0;
        if (header->length != expected_length) {
            return ERR_INVALID_PAYLOAD;
        }
    }

    if (session->id == 0) {
        return ERR_UNAUTHENTICATED;
    }
    if (session->room != NULL) {
        return ERR_UNAUTHORIZED;
    }
    if (header->type == MSG_CREATE_ROOM_REQ) {
        return create_room(lobby, session, name, capacity);
    }
    if (header->type == MSG_JOIN_ROOM_REQ) {
        return join_room(lobby, session, protocol_get_u32(body));
    }
    return ERR_SUCCESS;
}

static uint8_t handle_host_request(struct lobby *lobby, struct session *session,
                                   const struct message_header *header, uint64_t now_ms,
                                   struct session **target, struct game_event_batch *events)
{
    const uint8_t *body = session->input + PROTOCOL_HEADER_SIZE;
    char name[PROTOCOL_MAX_NAME + 1];
    if (header->type == MSG_INVITE_REQ) {
        size_t offset = 0;
        if (!protocol_get_name(body, header->length, &offset, name) ||
            offset != header->length) {
            return ERR_INVALID_PAYLOAD;
        }
    } else if (header->type == MSG_ROOM_SETTINGS_REQ) {
        if (header->length != 6) {
            return ERR_INVALID_PAYLOAD;
        }
        for (size_t i = 0; i < 6; i += 2) {
            uint16_t seconds = protocol_get_u16(body + i);
            if (seconds < PROTOCOL_MIN_PHASE_SEC || seconds > PROTOCOL_MAX_PHASE_SEC) {
                return ERR_INVALID_PAYLOAD;
            }
        }
    } else {
        size_t expected_length = header->type == MSG_KICK_REQ ? 4 : 0;
        if (header->length != expected_length) {
            return ERR_INVALID_PAYLOAD;
        }
    }

    if (session->id == 0) {
        return ERR_UNAUTHENTICATED;
    }
    struct room *room = session->room;
    if (room == NULL || room->members[0] != session) {
        return ERR_UNAUTHORIZED;
    }
    if (room->game.initialized) {
        return ERR_GAME_RUNNING;
    }
    if (header->type == MSG_ROOM_SETTINGS_REQ) {
        room->times = (struct phase_times){protocol_get_u16(body),
                                          protocol_get_u16(body + 2),
                                          protocol_get_u16(body + 4)};
        return ERR_SUCCESS;
    }
    if (header->type == MSG_START_GAME_REQ) {
        return start_game(room, now_ms, events);
    }
    if (header->type == MSG_INVITE_REQ) {
        *target = find_invitee(lobby, name);
    } else {
        *target = find_kick_target(room, protocol_get_u32(body));
    }
    return *target == NULL ? ERR_INVALID_TARGET : ERR_SUCCESS;
}

static bool chat_limit_reached(const struct session *session, uint64_t now_ms)
{
    return session->chat_count == MAX_CHAT_PER_SECOND &&
           now_ms - session->chat_times_ms[0] < 1000;
}

static void record_chat_message(struct session *session, uint64_t now_ms)
{
    if (session->chat_count == MAX_CHAT_PER_SECOND) {
        memmove(session->chat_times_ms, session->chat_times_ms + 1,
                (MAX_CHAT_PER_SECOND - 1) * sizeof session->chat_times_ms[0]);
        --session->chat_count;
    }
    session->chat_times_ms[session->chat_count++] = now_ms;
}

static uint8_t handle_game_request(struct session *session,
                                   const struct message_header *header,
                                   uint64_t now_ms, struct game_event_batch *events)
{
    const uint8_t *body = session->input + PROTOCOL_HEADER_SIZE;
    struct game_command command = {0};
    switch (header->type) {
    case MSG_CHAT_MSG:
        if (header->length < 2 || header->length > 1 + GAME_MAX_CHAT_BYTES ||
            body[0] > GAME_CHAT_DEAD ||
            memchr(body + 1, '\0', header->length - 1) != NULL) {
            return ERR_INVALID_PAYLOAD;
        }
        command.type = GAME_COMMAND_CHAT;
        command.data.chat.scope = body[0];
        command.data.chat.message = body + 1;
        command.data.chat.message_length = header->length - 1;
        break;
    case MSG_NIGHT_ACTION_REQ:
        if (header->length != 4) {
            return ERR_INVALID_PAYLOAD;
        }
        command.type = GAME_COMMAND_NIGHT_ACTION;
        command.data.night_action.target_player_id = protocol_get_u32(body);
        break;
    case MSG_DAY_VOTE_REQ:
        if (header->length != 4) {
            return ERR_INVALID_PAYLOAD;
        }
        command.type = GAME_COMMAND_DAY_VOTE;
        command.data.day_vote.target_player_id = protocol_get_u32(body);
        break;
    default:
        return ERR_INVALID_PAYLOAD;
    }

    if (session->id == 0) {
        return ERR_UNAUTHENTICATED;
    }
    struct room *room = session->room;
    if (room == NULL) {
        return ERR_UNAUTHORIZED;
    }
    if (!room->game.initialized) {
        return ERR_WRONG_PHASE;
    }
    bool is_chat = command.type == GAME_COMMAND_CHAT;
    if (is_chat && chat_limit_reached(session, now_ms)) {
        return ERR_RATE_LIMITED;
    }

    uint8_t status = game_handle_command(&room->game, session->id, now_ms, &command, events);
    if (is_chat && status == ERR_SUCCESS) {
        record_chat_message(session, now_ms);
    }
    return status;
}

uint8_t lobby_handle_request(struct lobby *lobby, struct session *session,
                             const struct message_header *header,
                             uint64_t now_ms, struct session **target,
                             struct game_event_batch *events)
{
    // Nếu người chơi chưa đăng nhập nhưng gửi sai định dạng, báo lỗi định dạng trước.
    switch (header->type) {
    case MSG_DEBUG_SKIP_REQ:
        if (header->length != 0) return ERR_INVALID_PAYLOAD;
        if (session->id == 0) return ERR_UNAUTHENTICATED;
        if (!lobby->debug_enabled || session->room == NULL ||
            session->room->members[0] != session) return ERR_UNAUTHORIZED;
        return game_skip_phase(&session->room->game, now_ms, events);
    case MSG_ROOM_LIST_REQ:
    case MSG_CREATE_ROOM_REQ:
    case MSG_JOIN_ROOM_REQ:
        return handle_room_selection(lobby, session, header);
    case MSG_START_GAME_REQ:
    case MSG_ROOM_SETTINGS_REQ:
    case MSG_INVITE_REQ:
    case MSG_KICK_REQ:
        return handle_host_request(lobby, session, header, now_ms, target, events);
    case MSG_NIGHT_ACTION_REQ:
    case MSG_DAY_VOTE_REQ:
    case MSG_CHAT_MSG:
        return handle_game_request(session, header, now_ms, events);
    case MSG_LEAVE_ROOM_REQ:
        if (header->length != 0) {
            return ERR_INVALID_PAYLOAD;
        }
        if (session->id == 0) {
            return ERR_UNAUTHENTICATED;
        }
        if (session->room == NULL) {
            return ERR_UNAUTHORIZED;
        }
        // Nếu đã hết giờ, phải chốt kết quả trước khi cho người chơi rời phòng.
        handle_room_timeout(session->room, now_ms);
        return ERR_SUCCESS;
    default:
        return ERR_INVALID_PAYLOAD;
    }
}

static void send_game_event(const struct room *room, const struct game_event *event)
{
    struct message_header header = {0};
    uint8_t body[PROTOCOL_MAX_BODY];
    switch (event->type) {
    case GAME_EVENT_ROLE_REVEAL: {
        uint8_t count = event->data.role_reveal.count;
        if (count == 0 || count > PROTOCOL_MAX_PLAYERS ||
            1 + (size_t)count * 5 > sizeof body || event->recipient_count != 1)
            return;
        const struct game_player *recipient =
            game_find_player(&room->game, event->recipient_ids[0]);
        if (recipient == NULL || !recipient->connected || recipient->alive)
            return;
        size_t connected_count = 0;
        for (size_t i = 0; i < room->game.player_count; ++i)
            if (room->game.players[i].connected) ++connected_count;
        if (count != connected_count) return;
        header.type = MSG_ROLE_REVEAL;
        header.length = 1 + count * 5;
        body[0] = count;
        for (size_t i = 0; i < count; ++i) {
            uint32_t id = event->data.role_reveal.player_ids[i];
            enum game_role role = event->data.role_reveal.roles[i];
            const struct game_player *player = game_find_player(&room->game, id);
            if (role < GAME_ROLE_WEREWOLF || role > GAME_ROLE_GUARD ||
                player == NULL || !player->connected || player->role != role)
                return;
            for (size_t j = 0; j < i; ++j)
                if (event->data.role_reveal.player_ids[j] == id) return;
            protocol_put_u32(body + 1 + i * 5, id);
            body[5 + i * 5] = (uint8_t)role;
        }
        break;
    }
    case GAME_EVENT_ROLE_ASSIGN:
        header.type = MSG_ROLE_ASSIGN;
        header.length = 1;
        body[0] = event->data.role_assign.role;
        break;
    case GAME_EVENT_WOLF_TEAM_INFO:
        header.type = MSG_WOLF_TEAM_INFO;
        body[0] = event->data.wolf_team_info.wolf_count;
        header.length = 1 + 4 * body[0];
        for (size_t i = 0; i < body[0]; ++i) {
            protocol_put_u32(body + 1 + 4 * i, event->data.wolf_team_info.wolf_ids[i]);
        }
        break;
    case GAME_EVENT_PHASE_CHANGE:
        header.type = MSG_PHASE_CHANGE;
        header.length = 11;
        body[0] = event->data.phase_change.phase;
        protocol_put_u16(body + 1, event->data.phase_change.duration_sec);
        protocol_put_u64(body + 3, event->data.phase_change.deadline_ms);
        break;
    case GAME_EVENT_SEER_RESULT:
        header.type = MSG_SEER_RESULT;
        header.length = 5;
        protocol_put_u32(body, event->data.seer_result.target_player_id);
        body[4] = event->data.seer_result.is_werewolf;
        break;
    case GAME_EVENT_WOLF_TARGET_UPDATE:
        header.type = MSG_WOLF_TARGET_UPDATE;
        header.length = 8;
        protocol_put_u32(body, event->data.wolf_target_update.wolf_id);
        protocol_put_u32(body + 4, event->data.wolf_target_update.target_player_id);
        break;
    case GAME_EVENT_NIGHT_RESULT:
        header.type = MSG_NIGHT_RESULT;
        header.length = 4;
        protocol_put_u32(body, event->data.night_result.killed_player_id);
        break;
    case GAME_EVENT_DAY_RESULT:
        header.type = MSG_DAY_RESULT;
        header.length = 4;
        protocol_put_u32(body, event->data.day_result.executed_player_id);
        break;
    case GAME_EVENT_CHAT:
        header.type = MSG_CHAT_NOTIF;
        header.length = 5 + event->data.chat.message_length;
        body[0] = event->data.chat.scope;
        protocol_put_u32(body + 1, event->data.chat.from_player_id);
        memcpy(body + 5, event->data.chat.message, event->data.chat.message_length);
        break;
    case GAME_EVENT_GAME_OVER:
        header.type = MSG_GAME_OVER;
        header.length = 1 + event->data.game_over.summary_length;
        body[0] = event->data.game_over.winner;
        memcpy(body + 1, event->data.game_over.summary,
               event->data.game_over.summary_length);
        break;
    default:
        return;
    }

    for (size_t i = 0; i < event->recipient_count; ++i) {
        for (size_t j = 0; j < room->count; ++j) {
            if (room->members[j]->id == event->recipient_ids[i]) {
                session_queue_message(room->members[j], header, body);
                break;
            }
        }
    }
}

void lobby_apply_game_result(struct room *room,
                             const struct game_event_batch *events)
{
    for (size_t i = 0; i < events->count; ++i) {
        send_game_event(room, &events->events[i]);
    }
    if (game_is_over(&room->game)) {
        // Client cần nhận kết quả ván đấu trước khi quay về phòng chờ.
        room->game = (struct game){0};
        broadcast_room_update(room);
    }
}

uint64_t lobby_next_game_deadline(const struct lobby *lobby)
{
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        uint64_t deadline = game_next_deadline_ms(&lobby->rooms[i].game);
        if (deadline < next) {
            next = deadline;
        }
    }
    return next;
}

void lobby_handle_game_timeouts(struct lobby *lobby, uint64_t now_ms)
{
    for (size_t i = 0; i < MAX_SESSIONS; ++i) {
        handle_room_timeout(&lobby->rooms[i], now_ms);
    }
}

void lobby_apply_after_response(struct session *session, uint8_t type,
                                uint64_t now_ms, struct session *target)
{
    switch (type) {
    case MSG_CREATE_ROOM_REQ:
    case MSG_JOIN_ROOM_REQ:
    case MSG_ROOM_SETTINGS_REQ:
        broadcast_room_update(session->room);
        break;
    case MSG_LEAVE_ROOM_REQ:
        lobby_remove_session(session, now_ms);
        break;
    case MSG_INVITE_REQ: {
        uint8_t body[4 + 1 + PROTOCOL_MAX_NAME];
        protocol_put_u32(body, session->room->id);
        size_t length = 4 + protocol_put_name(body + 4, session->username);
        struct message_header notice = {
            .type = MSG_INVITE_NOTIF,
            .length = (uint16_t)length
        };
        session_queue_message(target, notice, body);
        break;
    }
    case MSG_KICK_REQ: {
        const uint8_t reason = KICK_REASON_HOST;
        struct message_header notice = {
            .type = MSG_KICK_NOTIF,
            .length = sizeof reason
        };
        session_queue_message(target, notice, &reason);
        lobby_remove_session(target, now_ms);
        break;
    }
    }
}

