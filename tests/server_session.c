// Dùng socketpair để chủ động kiểm tra các lệnh trong cùng một lượt poll.
#include "../src/server/session.c"

#include <assert.h>

static void ready_night_action(int peer, struct session *session, uint32_t target)
{
    const struct message_header request = {
        .type = MSG_NIGHT_ACTION_REQ, .length = 4, .request_id = 1
    };
    protocol_encode_header(session->input, &request);
    session->input_size = PROTOCOL_HEADER_SIZE;
    uint8_t body[4];
    protocol_put_u32(body, target);
    assert(write(peer, body, sizeof body) == sizeof body);
}

static void test_cleanup_before_next_request(void)
{
    struct lobby lobby = {0};
    struct room *room = &lobby.rooms[0];
    const enum game_role roles[] = {
        GAME_ROLE_WEREWOLF, GAME_ROLE_SEER, GAME_ROLE_WEREWOLF,
        GAME_ROLE_GUARD, GAME_ROLE_VILLAGER, GAME_ROLE_VILLAGER, GAME_ROLE_VILLAGER
    };
    room->id = 1;
    room->count = sizeof roles / sizeof roles[0];
    room->game.initialized = true;
    room->game.phase = GAME_PHASE_NIGHT;
    room->game.deadline_ms = 30000;
    room->game.player_count = room->count;
    for (size_t i = 0; i < room->count; ++i) {
        struct session *session = &lobby.sessions[i];
        session->id = (uint32_t)i + 1;
        session->room = room;
        room->members[i] = session;
        room->game.players[i] = (struct game_player){
            .id = session->id, .role = roles[i], .alive = true, .connected = true
        };
    }

    int wolf[2], seer[2], slow[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, wolf) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, seer) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, slow) == 0);
    struct pollfd slots[MAX_SESSIONS + 1] = {
        {.fd = -1}, {.fd = wolf[0], .revents = POLLIN},
        {.fd = seer[0], .revents = POLLIN}, {.fd = slow[0]}
    };
    struct session *seer_session = &lobby.sessions[1];
    struct session *slow_session = &lobby.sessions[2];
    slow_session->output_size = sizeof slow_session->output;
    ready_night_action(wolf[1], &lobby.sessions[0], lobby.sessions[4].id);
    ready_night_action(seer[1], seer_session, slow_session->id);

    // Lệnh của Sói đầu tiên làm tràn bộ đệm của Sói thứ hai.
    // Khi xử lý lệnh soi của Tiên tri, Sói thứ hai đã mất kết nối.
    service_ready_sessions(slots, 4, &lobby, 1000);
    assert(slots[3].fd == -1);
    assert(!room->game.players[2].connected);
    assert(!room->game.players[1].night_action_submitted);
    struct message_header reply;
    protocol_decode_header(&reply, seer_session->output);
    assert(reply.type == MSG_ROOM_UPDATE);

    size_t offset = PROTOCOL_HEADER_SIZE + reply.length;
    assert(seer_session->output_size == offset + PROTOCOL_HEADER_SIZE);
    protocol_decode_header(&reply, seer_session->output + offset);
    assert(reply.type == MSG_RESPONSE && reply.request_id == 1 &&
           reply.status == ERR_INVALID_TARGET);

    close(wolf[0]);
    close(wolf[1]);
    close(seer[0]);
    close(seer[1]);
    close(slow[1]);
}

static void test_hangup_before_start(bool with_last_requests)
{
    struct lobby lobby = {.next_room_id = 2};
    struct room *room = &lobby.rooms[0];
    room->id = 1;
    room->count = 5;
    for (unsigned i = 0; i < room->count; ++i) {
        room->members[i] = &lobby.sessions[i];
        lobby.sessions[i].id = i + 1;
        lobby.sessions[i].room = room;
        lobby.sessions[i].idle_deadline_ms = 15000;
    }
    int host[2], peer[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, host) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, peer) == 0);
    struct pollfd slots[MAX_SESSIONS + 1];
    for (size_t i = 0; i <= MAX_SESSIONS; ++i) {
        slots[i].fd = -1;
    }
    slots[1].fd = host[0];
    slots[5].fd = peer[0];
    lobby.sessions[4].output_size = PROTOCOL_MAX_FRAME + 1;
    int timeout;
    nfds_t count = prepare_poll(slots, &lobby, 1000, 0, &timeout);
    assert(!(slots[5].events & POLLIN));
    // Mô phỏng lượt poll chỉ chờ ghi, không đăng ký POLLRDHUP.
    slots[5].events = POLLOUT;
    uint8_t frame[PROTOCOL_HEADER_SIZE];
    struct message_header request = {.type = MSG_START_GAME_REQ, .request_id = 1};
    protocol_encode_header(frame, &request);
    assert(write(host[1], frame, sizeof frame) == sizeof frame);
    if (with_last_requests) {
        request.type = MSG_LEAVE_ROOM_REQ;
        protocol_encode_header(frame, &request);
        assert(write(peer[1], frame, sizeof frame) == sizeof frame);
        // ID phòng chỉ tăng nếu server đọc đủ cả lệnh rời và lệnh tạo phòng.
        const uint8_t body[] = {1, 'x', 5};
        request = (struct message_header){
            .type = MSG_CREATE_ROOM_REQ, .request_id = 2, .length = sizeof body
        };
        protocol_encode_header(frame, &request);
        assert(write(peer[1], frame, sizeof frame) == sizeof frame);
        assert(write(peer[1], body, sizeof body) == sizeof body);
        assert(write(peer[1], frame, 1) == 1);
    }
    close(peer[1]);
    assert(poll(slots, count, 100) == 2);
    assert(slots[5].revents & POLLHUP);
    process_deadlines_and_disconnects(slots, count, &lobby, 1000);
    service_ready_sessions(slots, count, &lobby, 1000);
    assert(slots[5].fd == -1);
    assert(lobby.next_room_id == (with_last_requests ? 3 : 2));
    assert(lobby.rooms[1].id == 0);
    assert(room->count == 4 && !room->game.initialized);
    struct message_header reply;
    protocol_decode_header(&reply, lobby.sessions[0].output);
    assert(reply.type == MSG_ROOM_UPDATE);
    protocol_decode_header(&reply, lobby.sessions[0].output + PROTOCOL_HEADER_SIZE + reply.length);
    assert(reply.type == MSG_RESPONSE && reply.status == ERR_NOT_ENOUGH_PLAYERS);
    close(host[0]);
    close(host[1]);
}

static void test_log_game_errors(void)
{
    int log_pipe[2];
    assert(pipe(log_pipe) == 0);
    error_log_fd = log_pipe[1];
    struct lobby lobby = {0};
    struct room *room = &lobby.rooms[0];
    struct session *session = &lobby.sessions[0];
    room->id = 42;
    room->game.initialized = true;
    room->game.phase = (enum game_phase)99;
    room->game.deadline_ms = 1000;
    lobby_handle_game_timeouts(&lobby, 1000);

    session->id = 1;
    session->room = room;
    room->count = 1;
    room->members[0] = session;
    room->game.player_count = 1;
    room->game.players[0].id = session->id;
    lobby_remove_session(session, 1000);

    close(error_log_fd);
    error_log_fd = -1;
    char log[256] = {0};
    assert(read(log_pipe[0], log, sizeof log - 1) > 0);
    assert(strcmp(log, "Room 42: game timeout failed (0x03)\n"
                       "Room 42: game player departure failed (0x02)\n") == 0);
    close(log_pipe[0]);
}

static void test_debug_skip(void)
{
    struct lobby lobby = {0};
    struct room *room = &lobby.rooms[0];
    const uint32_t ids[] = {1, 2, 3, 4, 5};
    struct game_event_batch events = {0};
    const struct game_start_input input = {
        .player_ids = ids, .player_count = 5, .random_seed = 42,
        .times = {6, 7, 8}
    };
    assert(game_init(&room->game, &input, &events) == GAME_RESULT_OK);
    room->count = 5;
    for (size_t i = 0; i < 5; ++i) {
        room->members[i] = &lobby.sessions[i];
        lobby.sessions[i].id = ids[i];
        lobby.sessions[i].room = room;
    }
    struct session *host = room->members[0];
    struct message_header request = {.type = MSG_DEBUG_SKIP_REQ, .request_id = 1};
    struct session *target = NULL;
    struct game saved = room->game;
    assert(lobby_handle_request(&lobby, host, &request, 100, &target, &events) == ERR_UNAUTHORIZED);
    lobby.debug_enabled = true;
    assert(lobby_handle_request(&lobby, room->members[1], &request, 100,
                                &target, &events) == ERR_UNAUTHORIZED);
    assert(memcmp(&room->game, &saved, sizeof saved) == 0);
    request.length = 1;
    assert(lobby_handle_request(&lobby, host, &request, 100, &target, &events) == ERR_INVALID_PAYLOAD);
    request.length = 0;
    struct session outsider = {0};
    assert(lobby_handle_request(&lobby, &outsider, &request, 100,
                                &target, &events) == ERR_UNAUTHENTICATED);
    outsider.id = 99;
    assert(lobby_handle_request(&lobby, &outsider, &request, 100,
                                &target, &events) == ERR_UNAUTHORIZED);

    const enum game_phase phases[] = {
        GAME_PHASE_DAY_DISCUSS, GAME_PHASE_DAY_VOTE, GAME_PHASE_NIGHT
    };
    const uint64_t durations[] = {7000, 8000, 6000};
    for (size_t i = 0; i < 3; ++i) {
        uint64_t now = 100 + i;
        // Bỏ qua pha và để pha tự hết giờ phải cho cùng kết quả.
        struct game expected = room->game;
        struct game_event_batch expected_events = {0};
        expected.deadline_ms = now;
        assert(game_handle_timeout(&expected, now, &expected_events) == GAME_RESULT_OK);
        host->output_size = host->output_offset = 0;
        process_request(&lobby, host, &request, now);
        assert(room->game.phase == phases[i]);
        assert(room->game.phase_started_ms == now);
        assert(room->game.deadline_ms == now + durations[i]);
        assert(memcmp(&room->game, &expected, sizeof expected) == 0);
        struct message_header reply;
        protocol_decode_header(&reply, host->output);
        assert(reply.type == MSG_RESPONSE && reply.status == ERR_SUCCESS);
        assert(reply.request_id == request.request_id);
        protocol_decode_header(&reply, host->output + PROTOCOL_HEADER_SIZE);
        assert(reply.type == (i == 0 ? MSG_NIGHT_RESULT :
                              i == 1 ? MSG_PHASE_CHANGE : MSG_DAY_RESULT));
    }
    room->game.phase = GAME_PHASE_OVER;
    assert(lobby_handle_request(&lobby, host, &request, 104, &target, &events) == ERR_WRONG_PHASE);
    assert(events.count == 0);
    room->game = (struct game){0};
    assert(lobby_handle_request(&lobby, host, &request, 104, &target, &events) == ERR_WRONG_PHASE);
}

static void test_poll_limits(void)
{
    struct lobby lobby = {0};
    struct pollfd slots[MAX_SESSIONS + 1];
    for (size_t i = 0; i <= MAX_SESSIONS; ++i) {
        slots[i].fd = -1;
    }
    int timeout;
    assert(prepare_poll(slots, &lobby, 100, 0, &timeout) == 1);
    assert(timeout == -1);
    slots[1].fd = 7;
    struct session *session = &lobby.sessions[0];
    session->idle_deadline_ms = 700;
    session->frame_deadline_ms = 500;
    session->output_size = PROTOCOL_MAX_FRAME + 1;
    assert(prepare_poll(slots, &lobby, 100, 250, &timeout) == 2);
    assert(timeout == 150 && slots[1].events == (POLLOUT | POLLRDHUP));
    session->output_offset = 1;
    prepare_poll(slots, &lobby, 100, 0, &timeout);
    assert(timeout == 400 && slots[1].events == (POLLIN | POLLRDHUP | POLLOUT));
    session->close_after_reply = true;
    prepare_poll(slots, &lobby, 500, 0, &timeout);
    assert(timeout == 0 && slots[1].events == POLLOUT);
}

static void test_vote_disconnect(uint64_t idle_deadline, uint64_t frame_deadline)
{
    struct lobby lobby = {0};
    struct room *room = &lobby.rooms[0];
    room->count = 5;
    room->game.initialized = true;
    room->game.phase = GAME_PHASE_DAY_VOTE;
    room->game.deadline_ms = 1000;
    room->game.player_count = 5;
    for (uint32_t i = 0; i < 5; ++i) {
        room->members[i] = &lobby.sessions[i];
        lobby.sessions[i].id = i + 1;
        lobby.sessions[i].room = room;
        room->game.players[i] = (struct game_player){
            .id = i + 1, .alive = true, .connected = true,
            .role = i == 4 ? GAME_ROLE_WEREWOLF : GAME_ROLE_VILLAGER
        };
    }
    room->game.players[0].vote_submitted = true;
    room->game.players[0].vote_target_id = 5;
    lobby.sessions[0].idle_deadline_ms = idle_deadline;
    lobby.sessions[0].frame_deadline_ms = frame_deadline;
    bool expired_first = idle_deadline < 1000 || (frame_deadline && frame_deadline < 1000);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(shutdown(pair[1], SHUT_WR) == 0);
    struct pollfd slots[MAX_SESSIONS + 1] = {
        {.fd = -1}, {.fd = pair[0], .revents = POLLRDHUP}
    };
    process_deadlines_and_disconnects(slots, 2, &lobby, 1001);
    assert(lobby.sessions[0].room == NULL && room->count == 4);
    if (idle_deadline > 1001 && !expired_first) {
        // Phiếu đã được tính, người chơi vẫn nhận được kết quả trước khi socket đóng.
        assert(lobby.sessions[0].close_after_reply);
        slots[1].revents = POLLOUT;
        service_ready_sessions(slots, 2, &lobby, 1001);
        uint8_t result[PROTOCOL_HEADER_SIZE + 4];
        assert(recv(pair[1], result, sizeof result, MSG_WAITALL) == sizeof result);
        assert(result[0] == MSG_DAY_RESULT && protocol_get_u32(result + PROTOCOL_HEADER_SIZE) == 5);
    }
    assert(slots[1].fd == -1);
    close(pair[1]);
    struct message_header header;
    const uint8_t *frame = lobby.sessions[1].output;
    protocol_decode_header(&header, frame);
    if (expired_first) {
        assert(header.type == MSG_ROOM_UPDATE);
        frame += PROTOCOL_HEADER_SIZE + header.length;
        protocol_decode_header(&header, frame);
    }
    assert(header.type == MSG_DAY_RESULT);
    assert(protocol_get_u32(frame + PROTOCOL_HEADER_SIZE) == (expired_first ? 0 : 5));
}

static void test_chat_limit(void)
{
    struct lobby lobby = {0};
    struct room *room = &lobby.rooms[0];
    struct session *sender = &lobby.sessions[0];
    sender->room = room;
    sender->id = 1;
    room->game.initialized = true;
    room->game.phase = GAME_PHASE_DAY_DISCUSS;
    room->game.deadline_ms = 30000;
    room->game.player_count = 1;
    room->game.players[0] = (struct game_player){
        .id = 1, .alive = true, .connected = true, .role = GAME_ROLE_VILLAGER
    };
    struct game_event_batch events = {0};
    struct session *target = NULL;
    struct message_header chat = {.type = MSG_CHAT_MSG, .length = 2};
    sender->input[PROTOCOL_HEADER_SIZE] = GAME_CHAT_WEREWOLF;
    sender->input[PROTOCOL_HEADER_SIZE + 1] = 'a';
    assert(lobby_handle_request(&lobby, sender, &chat, 99, &target, &events) == ERR_UNAUTHORIZED);
    sender->input[PROTOCOL_HEADER_SIZE] = GAME_CHAT_VILLAGE;
    for (unsigned i = 0; i < 5; ++i) {
        assert(lobby_handle_request(&lobby, sender, &chat, 100 + i, &target, &events) == ERR_SUCCESS);
    }
    struct session *other = &lobby.sessions[1];
    other->id = 2;
    other->room = room;
    room->game.player_count = 2;
    room->game.players[1] = room->game.players[0];
    room->game.players[1].id = other->id;
    memcpy(other->input, sender->input, sizeof other->input);
    assert(lobby_handle_request(&lobby, other, &chat, 105, &target, &events) == ERR_SUCCESS);
    events.count = 0;
    assert(lobby_handle_request(&lobby, sender, &chat, 1099, &target, &events) == ERR_RATE_LIMITED);
    assert(events.count == 0);
    assert(lobby_handle_request(&lobby, sender, &chat, 1100, &target, &events) == ERR_SUCCESS);
    assert(lobby_handle_request(&lobby, sender, &chat, 1100, &target, &events) == ERR_RATE_LIMITED);
}

int main(void)
{
    test_hangup_before_start(false);
    test_hangup_before_start(true);
    puts("PASS: POLLHUP preserves complete requests and removes the player before START");
    test_poll_limits();
    test_vote_disconnect(2000, 0);
    test_vote_disconnect(999, 0);
    test_vote_disconnect(1000, 0);
    test_vote_disconnect(2000, 999);
    test_chat_limit();
    puts("PASS: poll limits, vote deadline ordering and per-session chat limit");
    test_cleanup_before_next_request();
    puts("PASS: clean up a session marked closing before the next request");
    test_log_game_errors();
    puts("PASS: log errors from game timeout and player departure");
    test_debug_skip();
    puts("PASS: debug skip permissions, one phase per request, deadlines and response ordering");
    return 0;
}
