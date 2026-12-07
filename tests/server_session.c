// Dùng socketpair để kiểm tra một lượt xử lý mà không phụ thuộc lịch chạy của TCP.
#include "../src/server/session.c"

#include <assert.h>

static void ready_night_action(int peer, struct session *session, uint32_t target)
{
    const struct message_header request = {
        .type = MSG_NIGHT_ACTION_REQ, .length = 4, .request_id = 1
    };
    protocol_encode_header(session->input, &request);
    session->received = PROTOCOL_HEADER_SIZE;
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
    slow_session->queued = sizeof slow_session->output;
    ready_night_action(wolf[1], &lobby.sessions[0], lobby.sessions[4].id);
    ready_night_action(seer[1], seer_session, slow_session->id);

    // Lệnh Sói đầu tiên làm tràn bộ đệm của Sói còn lại.
    service_ready_sessions(slots, 4, &lobby, 1000);
    assert(slots[3].fd == -1);
    assert(!room->game.players[2].connected);
    assert(!room->game.players[1].night_action_submitted);
    struct message_header reply;
    protocol_decode_header(&reply, seer_session->output);
    assert(reply.type == MSG_ROOM_UPDATE);

    slots[1].revents = 0;
    slots[2].revents = POLLOUT;
    service_ready_sessions(slots, 3, &lobby, 1001);
    assert(seer_session->queued == 0);
    slots[2].revents = POLLIN;
    service_ready_sessions(slots, 3, &lobby, 1002);
    protocol_decode_header(&reply, seer_session->output);
    assert(reply.type == MSG_RESPONSE && reply.request_id == 1 &&
           reply.status == ERR_INVALID_TARGET);

    close(wolf[0]);
    close(wolf[1]);
    close(seer[0]);
    close(seer[1]);
    close(slow[1]);
}

static void test_log_game_errors(void)
{
    int log_pipe[2];
    assert(pipe(log_pipe) == 0);
    log_fd = log_pipe[1];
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

    close(log_fd);
    log_fd = -1;
    char log[256] = {0};
    assert(read(log_pipe[0], log, sizeof log - 1) > 0);
    assert(strcmp(log, "Room 42: game timeout failed (0x03)\n"
                       "Room 42: game player departure failed (0x02)\n") == 0);
    close(log_pipe[0]);
}

int main(void)
{
    test_cleanup_before_next_request();
    puts("PASS: clean up a session marked closing before the next request");
    test_log_game_errors();
    puts("PASS: log errors from game timeout and player departure");
    return 0;
}
