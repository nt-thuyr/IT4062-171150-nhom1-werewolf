#define _POSIX_C_SOURCE 200809L

#include "client/lobby.h"
#include "client_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <locale.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *room_player_name(const struct client *client, uint32_t player_id)
{
    for (size_t i = 0; i < client->room.count; ++i) {
        if (client->room.players[i].id == player_id) {
            return client->room.players[i].name;
        }
    }
    return NULL;
}

static bool print_room_list(const uint8_t *body, size_t length)
{
    if (length < 2) {
        return false;
    }
    uint16_t count = protocol_get_u16(body);
    size_t offset = 2;
    if (tui_is_active()) {
        tui_log(TUI_LOG_SYSTEM, "Rooms: %u", (unsigned)count);
    } else {
        printf("Rooms: %u\n", (unsigned)count);
    }
    for (size_t i = 0; i < count; ++i) {
        if (length - offset < 4) {
            return false;
        }
        uint32_t id = protocol_get_u32(body + offset);
        offset += 4;
        char name[PROTOCOL_MAX_NAME + 1];
        if (!protocol_get_name(body, length, &offset, name) ||
            length - offset < 2) {
            return false;
        }
        unsigned players = body[offset++];
        unsigned capacity = body[offset++];
        if (id == 0 || players == 0 || players > capacity ||
            capacity < PROTOCOL_MIN_PLAYERS || capacity > PROTOCOL_MAX_PLAYERS) {
            return false;
        }
        if (tui_is_active()) {
            tui_log(TUI_LOG_SYSTEM, "Room #%" PRIu32 "  %s  (%u/%u)",
                    id, name, players, capacity);
        } else {
            printf("  room_id=%" PRIu32 " ", id);
            print_name(name);
            printf(" (%u/%u)\n", players, capacity);
        }
    }
    return offset == length;
}

static bool update_room(struct client *client, const uint8_t *body, size_t length)
{
    if (length < 9 || body[8] == 0 || body[8] > PROTOCOL_MAX_PLAYERS) {
        return false;
    }
    struct room_view room = {
        .id = protocol_get_u32(body),
        .host_id = protocol_get_u32(body + 4),
        .count = body[8]
    };
    size_t offset = 9;
    bool has_host = false;
    for (size_t i = 0; i < room.count; ++i) {
        if (length - offset < 4) {
            return false;
        }
        struct player *player = &room.players[i];
        player->id = protocol_get_u32(body + offset);
        offset += 4;
        if (player->id == 0 || !protocol_get_name(body, length, &offset, player->name)) {
            return false;
        }
        if (strcmp(player->name, client->username) == 0) {
            room.self_id = player->id;
        }
        if (player->id == room.host_id) {
            has_host = true;
        }
    }
    room.night_sec = PROTOCOL_DEFAULT_NIGHT_SEC;
    room.discuss_sec = PROTOCOL_DEFAULT_DISCUSS_SEC;
    room.vote_sec = PROTOCOL_DEFAULT_VOTE_SEC;
    if (length - offset == 6) {
        room.night_sec = protocol_get_u16(body + offset);
        room.discuss_sec = protocol_get_u16(body + offset + 2);
        room.vote_sec = protocol_get_u16(body + offset + 4);
        if (room.night_sec < PROTOCOL_MIN_PHASE_SEC ||
            room.night_sec > PROTOCOL_MAX_PHASE_SEC ||
            room.discuss_sec < PROTOCOL_MIN_PHASE_SEC ||
            room.discuss_sec > PROTOCOL_MAX_PHASE_SEC ||
            room.vote_sec < PROTOCOL_MIN_PHASE_SEC ||
            room.vote_sec > PROTOCOL_MAX_PHASE_SEC) {
            return false;
        }
        offset += 6;
    }
    if (offset != length || room.id == 0 || !has_host || room.self_id == 0) {
        return false;
    }

    // Chỉ cập nhật trạng thái sau khi kiểm tra đủ dữ liệu.
    if (client->room.id != room.id) {
        client->game = (struct game_view){0};
    }
    client->room = room;
    if (client->game.active && !client->game.over) {
        for (size_t i = 0; i < client->game.player_count; ++i) {
            if (room_player_name(client, client->game.player_ids[i]) == NULL) {
                client->game.alive[i] = false;
            }
        }
    }
    if (tui_is_active()) {
        tui_log(TUI_LOG_SYSTEM, "Room updated: #%" PRIu32 " with %u player(s)%s",
                room.id, (unsigned)room.count,
                room.self_id == room.host_id ? "; you are the host" : "");
        refresh_tui(client);
        return true;
    }
    print_rule(client, "ROOM", ANSI_GREEN);
    set_style(client, ANSI_CYAN);
    printf("%sRoom update: room_id=%" PRIu32 " host_id=%" PRIu32 " self_id=%" PRIu32 "\n",
           client->rich_terminal ? "" : "\n", room.id, room.host_id, room.self_id);
    set_style(client, ANSI_RESET);
    for (size_t i = 0; i < client->room.count; ++i) {
        const struct player *player = &client->room.players[i];
        printf("  %" PRIu32 " ", player->id);
        print_name(player->name);
        if (client->rich_terminal && player->id == room.host_id) {
            set_style(client, ANSI_YELLOW);
            fputs(" [HOST]", stdout);
            set_style(client, ANSI_RESET);
        }
        if (client->rich_terminal && player->id == room.self_id) {
            set_style(client, ANSI_CYAN);
            fputs(" [YOU]", stdout);
            set_style(client, ANSI_RESET);
        }
        putchar('\n');
    }
    set_style(client, room.self_id == room.host_id ? ANSI_YELLOW : ANSI_GREEN);
    puts(room.self_id == room.host_id ? "You are the host" : "You are a member");
    set_style(client, ANSI_RESET);
    return true;
}

static void print_request_error(const struct client *client, uint8_t status)
{
    if (tui_is_active()) {
        tui_log(TUI_LOG_ERROR, "%s", request_error_message(status));
        return;
    }
    set_style(client, ANSI_RED);
    if (client->rich_terminal) {
        fputs("[Error] ", stdout);
    }
    puts(request_error_message(status));
    set_style(client, ANSI_RESET);
}

// Phân biệt cập nhật đẩy với phản hồi lệnh đang chờ.
bool handle_message(struct client *client, const struct message_header *header)
{
    const uint8_t *body = client->input + PROTOCOL_HEADER_SIZE;
    if (header->type == MSG_ROOM_UPDATE) {
        return header->request_id == 0 && header->status == ERR_SUCCESS &&
               update_room(client, body, header->length);
    }
    if (header->type == MSG_INVITE_NOTIF) {
        char host[PROTOCOL_MAX_NAME + 1];
        size_t offset = 4;
        if (header->request_id != 0 || header->status != ERR_SUCCESS ||
            header->length < 5 || protocol_get_u32(body) == 0 ||
            !protocol_get_name(body, header->length, &offset, host) ||
            offset != header->length) {
            return false;
        }
        if (tui_is_active()) {
            tui_log(TUI_LOG_SYSTEM, "Invitation from %s: join room #%" PRIu32,
                    host, protocol_get_u32(body));
        }
        set_style(client, ANSI_CYAN);
        fputs("\nInvitation from ", stdout);
        print_name(host);
        printf(": join %" PRIu32 "\n", protocol_get_u32(body));
        set_style(client, ANSI_RESET);
        return true;
    }
    if (header->type == MSG_KICK_NOTIF) {
        if (header->request_id != 0 || header->status != ERR_SUCCESS ||
            header->length != 1 || body[0] != KICK_REASON_HOST) {
            return false;
        }
        client->room = (struct room_view){0};
        client->game = (struct game_view){0};
        if (tui_is_active()) {
            tui_log(TUI_LOG_ERROR, "Kicked by host; returned to lobby");
        }
        set_style(client, ANSI_RED);
        puts("\nKicked by host; returned to lobby");
        set_style(client, ANSI_RESET);
        return true;
    }
    if (game_push_type(header->type)) {
        return handle_game_push(client, header);
    }
    if (client->pending_type == 0 || header->request_id != client->pending_request_id) {
        return false;
    }
    if (header->type == MSG_ROOM_LIST_RESP && client->pending_type == MSG_ROOM_LIST_REQ &&
        header->status == ERR_SUCCESS) {
        if (!print_room_list(body, header->length)) {
            return false;
        }
    } else if (header->type == MSG_RESPONSE && header->length == 0) {
        if (header->status != ERR_SUCCESS) {
            print_request_error(client, header->status);
        } else if (client->pending_type == MSG_ROOM_LIST_REQ) {
            return false;
        } else {
            if (tui_is_active()) {
                const char *message = NULL;
                switch (client->pending_type) {
                case MSG_CREATE_ROOM_REQ: message = "Room created"; break;
                case MSG_JOIN_ROOM_REQ: message = "Room joined"; break;
                case MSG_INVITE_REQ: message = "Invitation sent"; break;
                case MSG_KICK_REQ: message = "Player kicked"; break;
                case MSG_LEAVE_ROOM_REQ: message = "Left room; returned to lobby"; break;
                case MSG_START_GAME_REQ: message = "Start accepted; waiting for game"; break;
                case MSG_NIGHT_ACTION_REQ: message = "Night action accepted"; break;
                case MSG_CHAT_MSG: message = "Chat sent"; break;
                case MSG_DAY_VOTE_REQ: message = "Vote accepted"; break;
                case MSG_ROOM_SETTINGS_REQ: message = "Room settings updated"; break;
                case MSG_DEBUG_SKIP_REQ: message = "Skip accepted"; break;
                default: break;
                }
                if (message != NULL) tui_log(TUI_LOG_SUCCESS, "%s", message);
            }
            set_style(client, ANSI_GREEN);
            switch (client->pending_type) {
            case MSG_CREATE_ROOM_REQ: puts("Room created"); break;
            case MSG_JOIN_ROOM_REQ: puts("Room joined"); break;
            case MSG_INVITE_REQ: puts("Invitation sent"); break;
            case MSG_KICK_REQ: puts("Player kicked"); break;
            case MSG_LEAVE_ROOM_REQ:
                client->room = (struct room_view){0};
                client->game = (struct game_view){0};
                puts("Left room; returned to lobby");
                break;
            case MSG_START_GAME_REQ:
                puts("Start accepted; waiting for role and phase from server");
                break;
            case MSG_NIGHT_ACTION_REQ: puts("Night action accepted"); break;
            case MSG_CHAT_MSG: puts("Chat sent"); break;
            case MSG_DAY_VOTE_REQ: puts("Vote accepted"); break;
            case MSG_ROOM_SETTINGS_REQ: puts("Room settings updated"); break;
            case MSG_DEBUG_SKIP_REQ: puts("Skip accepted"); break;
            default: return false;
            }
            set_style(client, ANSI_RESET);
        }
    } else {
        return false;
    }

    client->pending_type = 0;
    return true;
}

int run_lobby(int fd, const char *username)
{
    setlocale(LC_CTYPE, "");
    int flags = fcntl(fd, F_GETFL);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        perror("fcntl");
        return EXIT_FAILURE;
    }

    struct client client = {.username = username, .last_request_id = 1};
    if (!update_clock(&client)) {
        return EXIT_FAILURE;
    }
    client.heartbeat.last_pong_ms = client.now_ms;
    bool tui_enabled = tui_start();
    client.rich_terminal = !tui_enabled && isatty(STDOUT_FILENO);
    if (tui_enabled) {
        tui_log(TUI_LOG_SUCCESS, "Logged in as %s", username);
        tui_log(TUI_LOG_SYSTEM, "Press Ctrl+D to exit; type help for commands");
    }
    print_commands(&client);
    prompt(&client);
    int outcome = EXIT_SUCCESS;
    const char *connection_error = NULL;
    uint64_t last_remaining_sec = UINT64_MAX;
    for (;;) {
        if (!update_clock(&client)) {
            outcome = EXIT_FAILURE;
            break;
        }
        int timeout;
        if (!prepare_heartbeat(&client, &timeout)) {
            connection_error = "Disconnected from server (heartbeat timed out)";
            break;
        }
        if (tui_enabled && client.game.phase != 0 && client.heartbeat.sample_count != 0) {
            uint64_t remaining = phase_remaining_ms(&client);
            uint64_t seconds = seconds_rounded_up(remaining);
            if (seconds != last_remaining_sec) {
                refresh_tui(&client);
                last_remaining_sec = seconds;
            }
            if (remaining != 0) {
                int tick = (int)((remaining - 1) % 1000) + 1;
                if (timeout < 0 || tick < timeout) {
                    timeout = tick;
                }
            }
        }
        bool output_waiting = client.sent < client.queued;
        struct pollfd sources[] = {
            {.fd = fd, .events = POLLIN},
            {.fd = client.pending_type == 0 && !output_waiting ? STDIN_FILENO : -1,
             .events = POLLIN}
        };
        if (output_waiting) {
            sources[0].events |= POLLOUT;
        }
        // Chờ đồng thời dữ liệu server và thao tác terminal.
        if (poll(sources, 2, timeout) == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            outcome = EXIT_FAILURE;
            break;
        }
        if (!update_clock(&client)) {
            outcome = EXIT_FAILURE;
            break;
        }
        short events = sources[0].revents;
        if (events & POLLIN) {
            connection_error = read_server(fd, &client);
            if (connection_error != NULL) {
                break;
            }
        } else if (events & (POLLERR | POLLHUP | POLLNVAL)) {
            connection_error = "Disconnected from server";
            break;
        }
        if ((events & POLLOUT) && !write_request(fd, &client)) {
            connection_error = "Disconnected from server";
            break;
        }
        if (sources[1].revents & (POLLERR | POLLNVAL)) {
            fputs("Could not read terminal input\n", stderr);
            outcome = EXIT_FAILURE;
            break;
        }
        if (sources[1].revents & (POLLIN | POLLHUP)) {
            int result = tui_enabled ? read_tui_command(&client)
                                     : read_command(&client);
            if (result <= 0) {
                outcome = result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
                break;
            }
        }
    }
    tui_stop();
    if (connection_error != NULL) {
        fprintf(stderr, "%s\n", connection_error);
        return EXIT_FAILURE;
    }
    return outcome;
}
