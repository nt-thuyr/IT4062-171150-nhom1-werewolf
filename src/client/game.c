#include "client_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int game_player_index(const struct game_view *game, uint32_t player_id)
{
    for (size_t i = 0; i < game->player_count; ++i) {
        if (game->player_ids[i] == player_id) {
            return (int)i;
        }
    }
    return -1;
}

bool game_self_alive(const struct client *client)
{
    for (size_t i = 0; i < client->game.player_count; ++i) {
        if (client->game.player_ids[i] == client->room.self_id) {
            return client->game.alive[i];
        }
    }
    return false;
}

static void start_game_view(struct client *client)
{
    client->game = (struct game_view){.active = true};
    client->game.player_count = client->room.count;
    for (size_t i = 0; i < client->room.count; ++i) {
        client->game.player_ids[i] = client->room.players[i].id;
        client->game.alive[i] = true;
    }
}

static bool game_push_header_valid(const struct message_header *header)
{
    return header->request_id == 0 && header->status == ERR_SUCCESS;
}

bool game_push_type(uint8_t type)
{
    switch (type) {
    case MSG_ROLE_ASSIGN:
    case MSG_ROLE_REVEAL:
    case MSG_WOLF_TEAM_INFO:
    case MSG_PHASE_CHANGE:
    case MSG_SEER_RESULT:
    case MSG_WOLF_TARGET_UPDATE:
    case MSG_NIGHT_RESULT:
    case MSG_DAY_RESULT:
    case MSG_GAME_OVER:
    case MSG_CHAT_NOTIF:
        return true;
    }
    return false;
}

bool handle_game_push(struct client *client, const struct message_header *header)
{
    const uint8_t *body = client->input + PROTOCOL_HEADER_SIZE;
    if (!game_push_header_valid(header)) {
        return false;
    }

    switch (header->type) {
    case MSG_ROLE_REVEAL: {
        int self = game_player_index(&client->game, client->room.self_id);
        if (!client->game.active || client->game.over || self < 0 ||
            client->game.alive[self] || client->game.roles_revealed || header->length < 1)
            return false;
        uint8_t count = body[0];
        if (count == 0 || count > PROTOCOL_MAX_PLAYERS ||
            header->length != 1 + (size_t)count * 5)
            return false;
        bool known[PROTOCOL_MAX_PLAYERS] = {0};
        enum protocol_role roles[PROTOCOL_MAX_PLAYERS] = {0};
        for (size_t i = 0; i < count; ++i) {
            uint32_t id = protocol_get_u32(body + 1 + i * 5);
            uint8_t role = body[5 + i * 5];
            int index = game_player_index(&client->game, id);
            if (index < 0 || known[index] || role < PROTOCOL_ROLE_WEREWOLF ||
                role > PROTOCOL_ROLE_GUARD || room_player_name(client, id) == NULL)
                return false;
            known[index] = true;
            roles[index] = (enum protocol_role)role;
        }
        if (!known[self] || roles[self] != client->game.role || count != client->room.count)
            return false;
        memcpy(client->game.role_known, known, sizeof known);
        memcpy(client->game.revealed_roles, roles, sizeof roles);
        client->game.roles_revealed = true;
        for (size_t i = 0; i < client->game.player_count; ++i) {
            if (!known[i]) continue;
            show_message(TUI_LOG_SYSTEM, "Role reveal: %s (#%" PRIu32 ") -> %s",
                         room_player_name(client, client->game.player_ids[i]),
                         client->game.player_ids[i], role_name(roles[i]));
        }
        return true;
    }
    case MSG_ROLE_ASSIGN:
        if (header->length != 1 || body[0] < PROTOCOL_ROLE_WEREWOLF ||
            body[0] > PROTOCOL_ROLE_GUARD || client->room.id == 0) {
            return false;
        }
        if (!client->game.active || client->game.over) {
            start_game_view(client);
        }
        client->game.role = (enum protocol_role)body[0];
        if (tui_is_active()) {
            tui_log(client->game.role == PROTOCOL_ROLE_WEREWOLF
                        ? TUI_LOG_WOLVES : TUI_LOG_SUCCESS,
                    "Game started. Your role is %s",
                    role_name(client->game.role));
        }
        print_rule(client, "GAME STARTED", ANSI_YELLOW);
        set_style(client, client->game.role == PROTOCOL_ROLE_WEREWOLF ? ANSI_RED : ANSI_CYAN);
        printf("%sGame started. Your role is %s\n", client->rich_terminal ? "" : "\n",
               role_name(client->game.role));
        set_style(client, ANSI_RESET);
        return true;
    case MSG_WOLF_TEAM_INFO: {
        if (header->length < 1 || client->game.role != PROTOCOL_ROLE_WEREWOLF) {
            return false;
        }
        uint8_t count = body[0];
        if (count == 0 || count > PROTOCOL_MAX_PLAYERS ||
            header->length != 1 + (size_t)count * 4) {
            return false;
        }
        uint32_t ids[PROTOCOL_MAX_PLAYERS];
        bool has_self = false;
        for (size_t i = 0; i < count; ++i) {
            ids[i] = protocol_get_u32(body + 1 + i * 4);
            if (game_player_index(&client->game, ids[i]) < 0) {
                return false;
            }
            for (size_t j = 0; j < i; ++j) {
                if (ids[i] == ids[j]) {
                    return false;
                }
            }
            has_self = has_self || ids[i] == client->room.self_id;
        }
        if (!has_self) {
            return false;
        }
        client->game.wolf_count = count;
        memcpy(client->game.wolf_ids, ids, count * sizeof ids[0]);
        if (tui_is_active()) {
            for (size_t i = 0; i < count; ++i) {
                const char *name = room_player_name(client, ids[i]);
                tui_log(TUI_LOG_WOLVES, "Wolf teammate: %s (#%" PRIu32 ")",
                        name == NULL ? "unknown" : name, ids[i]);
            }
        }
        set_style(client, ANSI_RED);
        fputs("Wolf team:", stdout);
        for (size_t i = 0; i < count; ++i) {
            fputs(" ", stdout);
            print_player_id(client, ids[i]);
        }
        putchar('\n');
        set_style(client, ANSI_RESET);
        return true;
    }
    case MSG_PHASE_CHANGE: {
        if (header->length != 11 || body[0] < PROTOCOL_PHASE_NIGHT ||
            body[0] > PROTOCOL_PHASE_DAY_VOTE) {
            return false;
        }
        uint16_t duration = protocol_get_u16(body + 1);
        if (duration == 0) {
            return false;
        }
        if (!client->game.active || client->game.over) {
            start_game_view(client);
        }
        client->game.phase = (enum protocol_phase)body[0];
        client->game.deadline_ms = protocol_get_u64(body + 3);
        if (tui_is_active()) {
            tui_log(client->game.phase == PROTOCOL_PHASE_NIGHT
                        ? TUI_LOG_NIGHT : client->game.phase == PROTOCOL_PHASE_DAY_VOTE
                        ? TUI_LOG_VOTE : TUI_LOG_SYSTEM,
                    "Phase changed to %s (%u seconds)",
                    phase_name(client->game.phase), (unsigned)duration);
        }
        const char *phase_color = client->game.phase == PROTOCOL_PHASE_NIGHT
            ? ANSI_MAGENTA : client->game.phase == PROTOCOL_PHASE_DAY_VOTE
            ? ANSI_YELLOW : ANSI_CYAN;
        print_rule(client, phase_name(client->game.phase), phase_color);
        set_style(client, phase_color);
        printf("%sPhase: %s (%u seconds)\n", client->rich_terminal ? "" : "\n",
               phase_name(client->game.phase), (unsigned)duration);
        set_style(client, ANSI_RESET);
        if (!game_self_alive(client)) {
            show_message(TUI_LOG_SYSTEM, "Dead players may use chat <text> in every phase");
        }
        if (client->game.phase == PROTOCOL_PHASE_NIGHT) {
            puts("Use act <player_id> if your role has a night action");
            if (client->game.role == PROTOCOL_ROLE_WEREWOLF) {
                puts("Wolves may use chat <text> for private night chat");
            }
        } else if (client->game.phase == PROTOCOL_PHASE_DAY_DISCUSS) {
            puts("Living players may use chat <text>");
        } else {
            puts("Living players may use vote <player_id|0>");
        }
        return true;
    }
    case MSG_SEER_RESULT: {
        if (header->length != 5 || client->game.role != PROTOCOL_ROLE_SEER ||
            body[4] > 1 || game_player_index(&client->game,
                                             protocol_get_u32(body)) < 0) {
            return false;
        }
        if (tui_is_active()) {
            uint32_t id = protocol_get_u32(body);
            const char *name = room_player_name(client, id);
            tui_log(TUI_LOG_NIGHT, "Seer result: %s (#%" PRIu32 ") is %sa werewolf",
                    name == NULL ? "unknown" : name, id, body[4] ? "" : "not ");
        }
        set_style(client, ANSI_MAGENTA);
        if (client->rich_terminal) fputs("[Seer] ", stdout);
        fputs("Seer result: ", stdout);
        print_player_id(client, protocol_get_u32(body));
        puts(body[4] ? " is a werewolf" : " is not a werewolf");
        set_style(client, ANSI_RESET);
        return true;
    }
    case MSG_WOLF_TARGET_UPDATE: {
        if (header->length != 8 || client->game.role != PROTOCOL_ROLE_WEREWOLF) {
            return false;
        }
        uint32_t wolf_id = protocol_get_u32(body);
        uint32_t target_id = protocol_get_u32(body + 4);
        if (game_player_index(&client->game, wolf_id) < 0 ||
            game_player_index(&client->game, target_id) < 0) {
            return false;
        }
        if (tui_is_active()) {
            const char *wolf_name = room_player_name(client, wolf_id);
            const char *target_name = room_player_name(client, target_id);
            tui_log(TUI_LOG_WOLVES, "%s chose %s as wolf target",
                    wolf_name == NULL ? "A wolf" : wolf_name,
                    target_name == NULL ? "unknown" : target_name);
        }
        set_style(client, ANSI_RED);
        if (client->rich_terminal) fputs("[Wolves] ", stdout);
        fputs("Wolf target: ", stdout);
        print_player_id(client, wolf_id);
        fputs(" chose ", stdout);
        print_player_id(client, target_id);
        putchar('\n');
        set_style(client, ANSI_RESET);
        return true;
    }
    case MSG_NIGHT_RESULT:
    case MSG_DAY_RESULT: {
        if (header->length != 4) {
            return false;
        }
        uint32_t player_id = protocol_get_u32(body);
        if (player_id != 0) {
            int index = game_player_index(&client->game, player_id);
            if (index < 0 || !client->game.alive[index]) {
                return false;
            }
            client->game.alive[index] = false;
        }
        if (header->type == MSG_NIGHT_RESULT) {
            if (tui_is_active()) {
                const char *name = room_player_name(client, player_id);
                if (player_id == 0) {
                    tui_log(TUI_LOG_NIGHT, "Nobody died tonight");
                } else {
                    tui_log(TUI_LOG_NIGHT, "%s (#%" PRIu32 ") died tonight",
                            name == NULL ? "A player" : name, player_id);
                }
            }
            set_style(client, ANSI_MAGENTA);
            if (client->rich_terminal) fputs("[Night] ", stdout);
            if (player_id == 0) {
                puts("Night result: nobody died");
            } else {
                fputs("Night result: ", stdout);
                print_player_id(client, player_id);
                puts(" died");
            }
        } else if (player_id == 0) {
            if (tui_is_active())
                tui_log(TUI_LOG_VOTE, "Nobody was executed");
            set_style(client, ANSI_YELLOW);
            if (client->rich_terminal) fputs("[Vote] ", stdout);
            puts("Day result: nobody was executed");
        } else {
            if (tui_is_active()) {
                const char *name = room_player_name(client, player_id);
                tui_log(TUI_LOG_VOTE, "%s (#%" PRIu32 ") was executed",
                        name == NULL ? "A player" : name, player_id);
            }
            set_style(client, ANSI_YELLOW);
            if (client->rich_terminal) fputs("[Vote] ", stdout);
            fputs("Day result: ", stdout);
            print_player_id(client, player_id);
            puts(" was executed");
        }
        set_style(client, ANSI_RESET);
        return true;
    }
    case MSG_CHAT_NOTIF: {
        if (header->length < 6 || header->length > 5 + PROTOCOL_MAX_CHAT_BYTES ||
            body[0] > PROTOCOL_CHAT_DEAD ||
            memchr(body + 5, '\0', header->length - 5) != NULL) {
            return false;
        }
        uint32_t from_id = protocol_get_u32(body + 1);
        int from_index = game_player_index(&client->game, from_id);
        int self = game_player_index(&client->game, client->room.self_id);
        if (from_id == 0 || from_index < 0 ||
            (body[0] == PROTOCOL_CHAT_DEAD &&
             (!client->game.active || client->game.over || self < 0 ||
              client->game.alive[self] || client->game.alive[from_index])) ||
            (body[0] == PROTOCOL_CHAT_WEREWOLF &&
             client->game.role != PROTOCOL_ROLE_WEREWOLF)) {
            return false;
        }
        set_style(client, body[0] == PROTOCOL_CHAT_WEREWOLF ? ANSI_RED : ANSI_GREEN);
        fputs(body[0] == PROTOCOL_CHAT_DEAD ? "[Dead] " :
              body[0] == PROTOCOL_CHAT_WEREWOLF ? "[Wolves] " : "[Village] ",
              stdout);
        print_player_id(client, from_id);
        fputs(": ", stdout);
        char message[PROTOCOL_MAX_CHAT_BYTES + 1];
        size_t message_length = header->length - 5;
        memcpy(message, body + 5, message_length);
        message[message_length] = '\0';
        if (tui_is_active()) {
            const char *name = room_player_name(client, from_id);
            tui_log(body[0] == PROTOCOL_CHAT_DEAD ? TUI_LOG_SYSTEM :
                    body[0] == PROTOCOL_CHAT_WEREWOLF
                        ? TUI_LOG_WOLVES : TUI_LOG_VILLAGE,
                    "%s%s: %s", body[0] == PROTOCOL_CHAT_DEAD ? "[Dead] " : "",
                    name == NULL ? "unknown" : name, message);
        }
        print_name(message);
        putchar('\n');
        set_style(client, ANSI_RESET);
        return true;
    }
    case MSG_GAME_OVER: {
        if (header->length < 1 || header->length > 1 + PROTOCOL_MAX_SUMMARY_BYTES ||
            body[0] > PROTOCOL_FACTION_WEREWOLF ||
            memchr(body + 1, '\0', header->length - 1) != NULL) {
            return false;
        }
        client->game.active = true;
        client->game.over = true;
        client->game.winner = (enum protocol_faction)body[0];
        client->game.phase = 0;
        print_rule(client, "GAME OVER", ANSI_YELLOW);
        set_style(client, body[0] == PROTOCOL_FACTION_WEREWOLF ? ANSI_RED : ANSI_GREEN);
        show_message(body[0] == PROTOCOL_FACTION_WEREWOLF
                         ? TUI_LOG_WOLVES : TUI_LOG_SUCCESS,
                     "Game over: %s", winner_name(client->game.winner));
        if (header->length > 1) {
            char summary[PROTOCOL_MAX_SUMMARY_BYTES + 1];
            size_t summary_length = header->length - 1;
            memcpy(summary, body + 1, summary_length);
            summary[summary_length] = '\0';
            if (tui_is_active()) {
                tui_log(TUI_LOG_SYSTEM, "%s", summary);
            } else {
                print_name(summary);
                putchar('\n');
            }
        }
        puts("You can keep watching room events");
        set_style(client, ANSI_RESET);
        return true;
    }
    default:
        return false;
    }
}
