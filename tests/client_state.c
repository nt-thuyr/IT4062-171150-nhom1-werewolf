#include "../src/client/client_internal.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_clock_and_request_queue(void)
{
    struct client client = {0};
    client.game.phase = PROTOCOL_PHASE_NIGHT;
    client.game.deadline_ms = 12000;
    client.now_ms = 1500;
    client.heartbeat.sample_count = 3;
    client.heartbeat.sample_index = 0;
    client.heartbeat.samples[0] = (struct clock_sample){1000, 20000, 20};
    client.heartbeat.samples[1] = (struct clock_sample){1000, 10000, 4};
    client.heartbeat.samples[2] = (struct clock_sample){1000, 30000, 12};
    assert(phase_remaining_ms(&client) == 1500); /* Choose minimum RTT, not newest. */
    client.game.deadline_ms = 9999;
    assert(phase_remaining_ms(&client) == 0);
    client.game.deadline_ms = 12000;
    client.now_ms = 4000;
    assert(phase_remaining_ms(&client) == 0);
    assert(seconds_rounded_up(1000) == 1 && seconds_rounded_up(1001) == 2);

    client.last_request_id = UINT32_MAX;
    const uint8_t payload[] = {1, 2, 3};
    assert(queue_request(&client, MSG_CHAT_MSG, payload, sizeof payload));
    struct message_header header;
    protocol_decode_header(&header, client.output);
    assert(header.request_id == 1 && header.length == sizeof payload);
    assert(header.type == MSG_CHAT_MSG && client.pending_request_id == 1);
    assert(memcmp(client.output + PROTOCOL_HEADER_SIZE, payload, sizeof payload) == 0);
    struct client saved = client;
    assert(!queue_request(&client, MSG_DEBUG_SKIP_REQ, NULL, 0));
    assert(memcmp(&client, &saved, sizeof saved) == 0);
    client.pending_type = 0;
    assert(!queue_request(&client, MSG_DEBUG_SKIP_REQ, NULL, 0)); /* Unsent bytes. */
    client.sent = client.queued;
    assert(!queue_request(&client, MSG_CHAT_MSG, payload, PROTOCOL_MAX_BODY + 1));
    assert(queue_request(&client, MSG_DEBUG_SKIP_REQ, NULL, 0));
    assert(client.pending_request_id == 2 && client.queued == PROTOCOL_HEADER_SIZE);

    client = (struct client){0};
    client.now_ms = 100;
    client.heartbeat.last_pong_ms = 100;
    client.heartbeat.next_ping_ms = 200;
    int timeout;
    assert(prepare_heartbeat(&client, &timeout) && timeout == 100);
    client.now_ms = 200;
    assert(prepare_heartbeat(&client, &timeout));
    protocol_decode_header(&header, client.output);
    assert(header.type == MSG_PING && header.length == PROTOCOL_HEARTBEAT_BODY_SIZE);
    client.now_ms = 100 + PONG_TIMEOUT_MS;
    assert(!prepare_heartbeat(&client, &timeout));
    client.heartbeat.unavailable = true;
    assert(prepare_heartbeat(&client, &timeout) && timeout == -1);
}

static void test_reveal_is_atomic_and_resets(void)
{
    struct client client = {0};
    client.room.id = 7;
    client.room.self_id = 1;
    client.room.count = 3;
    client.game.active = true;
    client.game.role = PROTOCOL_ROLE_SEER;
    client.game.player_count = 3;
    uint8_t *body = client.input + PROTOCOL_HEADER_SIZE;
    body[0] = 3;
    for (size_t i = 0; i < 3; ++i) {
        client.room.players[i].id = client.game.player_ids[i] = (uint32_t)i + 1;
        snprintf(client.room.players[i].name, sizeof client.room.players[i].name,
                 "player%zu", i + 1);
        client.game.alive[i] = i != 0;
        protocol_put_u32(body + 1 + i * 5, (uint32_t)i + 1);
        body[5 + i * 5] = i == 0 ? PROTOCOL_ROLE_SEER : PROTOCOL_ROLE_WEREWOLF;
    }
    struct message_header header = {.type = MSG_ROLE_REVEAL, .length = 16};
    struct game_view saved = client.game;
    body[15] = 99; /* Valid prefix followed by a bad role cannot partly commit. */
    assert(!handle_game_push(&client, &header));
    assert(memcmp(&client.game, &saved, sizeof saved) == 0);
    body[15] = PROTOCOL_ROLE_GUARD;
    assert(handle_game_push(&client, &header));
    assert(client.game.roles_revealed && client.game.role_known[0]);
    assert(client.game.role_known[1] && client.game.role_known[2]);
    assert(client.game.revealed_roles[2] == PROTOCOL_ROLE_GUARD);
    saved = client.game;
    assert(!handle_game_push(&client, &header));
    assert(memcmp(&client.game, &saved, sizeof saved) == 0);
    client.game.over = true;
    header.type = MSG_ROLE_ASSIGN;
    header.length = 1;
    body[0] = PROTOCOL_ROLE_VILLAGER;
    assert(handle_game_push(&client, &header));
    assert(!client.game.over && !client.game.roles_revealed);
    for (size_t i = 0; i < 3; ++i) {
        assert(client.game.alive[i] && !client.game.role_known[i]);
        assert(client.game.revealed_roles[i] == 0);
    }
}

static void test_name_parser_does_not_partly_commit(void)
{
    uint8_t body[] = {3, 'b', 'o', 'b'};
    char name[PROTOCOL_MAX_NAME + 1] = "unchanged";
    size_t offset = 0;
    assert(!protocol_get_name(body, 3, &offset, name));
    assert(offset == 0 && strcmp(name, "unchanged") == 0);
    body[2] = 0;
    assert(!protocol_get_name(body, sizeof body, &offset, name));
    assert(offset == 0 && strcmp(name, "unchanged") == 0);
    body[2] = 'o';
    assert(protocol_get_name(body, sizeof body, &offset, name));
    assert(offset == sizeof body && strcmp(name, "bob") == 0);
    assert(!protocol_get_name(body, sizeof body, &offset, name));
    assert(offset == sizeof body && strcmp(name, "bob") == 0);
}

int main(void)
{
    test_clock_and_request_queue();
    test_reveal_is_atomic_and_resets();
    test_name_parser_does_not_partly_commit();
    puts("PASS: clock selection, request queue, atomic reveal/reset and name parsing");
    return 0;
}
