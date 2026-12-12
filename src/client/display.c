#include "client_internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

const char *request_error_message(uint8_t status)
{
    switch (status) {
    case ERR_UNAUTHENTICATED: return "Log in before sending this command.";
    case ERR_UNAUTHORIZED: return "You cannot use this command in your current room or role.";
    case ERR_WRONG_PHASE: return "This command is unavailable during the current game phase.";
    case ERR_INVALID_TARGET: return "The selected player is unavailable or cannot be targeted.";
    case ERR_ROOM_FULL: return "This room is full.";
    case ERR_USERNAME_EXIST: return "This username is already in use.";
    case ERR_GAME_RUNNING: return "This room already has a game in progress.";
    case ERR_INVALID_PAYLOAD: return "The server received an invalid request.";
    case ERR_ROOM_NOT_FOUND: return "This room no longer exists or the room ID is incorrect.";
    case ERR_NOT_ENOUGH_PLAYERS: return "At least 5 players are needed to start the game.";
    case ERR_RATE_LIMITED: return "You are sending requests too quickly. Try again shortly.";
    case ERR_INTERNAL: return "The server could not complete the request. Try again.";
    default: return "The server returned an unexpected error.";
    }
}

void show_message(enum tui_log_kind kind, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    if (tui_is_active()) {
        char message[PROTOCOL_MAX_CHAT_BYTES + 160];
        vsnprintf(message, sizeof message, format, arguments);
        tui_log(kind, "%s", message);
    } else {
        vprintf(format, arguments);
        putchar('\n');
    }
    va_end(arguments);
}

void set_style(const struct client *client, const char *style)
{
    if (client->rich_terminal) {
        fputs(style, stdout);
    }
}

void print_rule(const struct client *client, const char *title, const char *color)
{
    if (!client->rich_terminal) {
        return;
    }
    set_style(client, color);
    set_style(client, ANSI_BOLD);
    printf("\n==================== %s ====================\n", title);
    set_style(client, ANSI_RESET);
}

static const char *prompt_state(const struct client *client)
{
    if (client->room.id == 0) {
        return "LOBBY";
    }
    if (!client->game.active) {
        return client->room.self_id == client->room.host_id ? "ROOM/HOST" : "ROOM";
    }
    if (client->game.over) {
        return "GAME OVER";
    }
    switch (client->game.phase) {
    case PROTOCOL_PHASE_NIGHT: return "NIGHT";
    case PROTOCOL_PHASE_DAY_DISCUSS: return "DAY/CHAT";
    case PROTOCOL_PHASE_DAY_VOTE: return "DAY/VOTE";
    }
    return "GAME";
}

static const char *prompt_color(const struct client *client)
{
    if (client->game.active && !client->game.over) {
        if (client->game.phase == PROTOCOL_PHASE_NIGHT) return ANSI_MAGENTA;
        if (client->game.phase == PROTOCOL_PHASE_DAY_VOTE) return ANSI_YELLOW;
        return ANSI_CYAN;
    }
    return client->room.id == 0 ? ANSI_BLUE : ANSI_GREEN;
}

void prompt(const struct client *client)
{
    if (tui_is_active()) {
        refresh_tui(client);
        return;
    }
    if (client->rich_terminal) {
        set_style(client, ANSI_BOLD);
        set_style(client, prompt_color(client));
        print_name(client->username);
        printf(" [%s]", prompt_state(client));
        set_style(client, ANSI_RESET);
    }
    fputs("> ", stdout);
    fflush(stdout);
}

void print_name(const char *name)
{
    mbstate_t state = {0};
    size_t remaining = strlen(name);
    while (remaining != 0) {
        wchar_t character;
        size_t width = mbrtowc(&character, name, remaining, &state);
        if (width == (size_t)-1 || width == (size_t)-2) {
            state = (mbstate_t){0};
            width = 1;
        } else if (iswprint(character) && character != L'\\') {
            fwrite(name, 1, width, stdout);
            name += width;
            remaining -= width;
            continue;
        }
        for (size_t i = 0; i < width; ++i) {
            printf("\\x%02x", (unsigned)(unsigned char)name[i]);
        }
        name += width;
        remaining -= width;
    }
}

void refresh_tui(const struct client *client)
{
    if (!tui_is_active()) return;
    struct tui_view view = {
        .username = client->username,
        .room_id = client->room.id,
        .is_host = client->room.id != 0 &&
                   client->room.self_id == client->room.host_id,
        .game_active = client->game.active,
        .game_over = client->game.over,
        .role = client->game.role,
        .phase = client->game.phase,
        .self_alive = game_self_alive(client),
        .winner_name = winner_name(client->game.winner),
        .clock_synced = client->heartbeat.sample_count != 0,
        .clock_unavailable = client->heartbeat.unavailable,
        .remaining_sec = seconds_rounded_up(phase_remaining_ms(client))
    };
    if (client->game.active && !client->game.over) {
        view.player_count = client->game.player_count;
        for (size_t i = 0; i < view.player_count; ++i) {
            uint32_t id = client->game.player_ids[i];
            const char *name = room_player_name(client, id);
            view.players[i] = (struct tui_player_view){
                .id = id,
                .name = name == NULL ? "(left room)" : name,
                .alive = client->game.alive[i],
                .alive_known = true,
                .is_self = id == client->room.self_id,
                .is_host = id == client->room.host_id
            };
        }
    } else {
        view.player_count = client->room.count;
        for (size_t i = 0; i < view.player_count; ++i) {
            const struct player *player = &client->room.players[i];
            view.players[i] = (struct tui_player_view){
                .id = player->id,
                .name = player->name,
                .is_self = player->id == client->room.self_id,
                .is_host = player->id == client->room.host_id
            };
        }
    }
    tui_draw(&view, client->command);
}

void print_player_id(const struct client *client, uint32_t player_id)
{
    const char *name = room_player_name(client, player_id);
    if (name != NULL) {
        print_name(name);
    } else {
        printf("player #%" PRIu32, player_id);
    }
}

const char *role_name(enum protocol_role role)
{
    switch (role) {
    case PROTOCOL_ROLE_WEREWOLF: return "Werewolf";
    case PROTOCOL_ROLE_VILLAGER: return "Villager";
    case PROTOCOL_ROLE_SEER: return "Seer";
    case PROTOCOL_ROLE_GUARD: return "Guard";
    }
    return "Unknown";
}

const char *phase_name(enum protocol_phase phase)
{
    switch (phase) {
    case PROTOCOL_PHASE_NIGHT: return "Night";
    case PROTOCOL_PHASE_DAY_DISCUSS: return "Day discussion";
    case PROTOCOL_PHASE_DAY_VOTE: return "Day vote";
    }
    return "Unknown";
}

const char *winner_name(enum protocol_faction winner)
{
    switch (winner) {
    case PROTOCOL_FACTION_VILLAGE: return "village wins";
    case PROTOCOL_FACTION_WEREWOLF: return "werewolves win";
    default: return "game cancelled";
    }
}

static void print_time_left(const struct client *client)
{
    if (client->heartbeat.unavailable) {
        puts("Time left: unavailable");
    } else if (client->heartbeat.sample_count == 0) {
        puts("Time left: synchronizing");
    } else {
        printf("Time left: %" PRIu64 " seconds\n",
               seconds_rounded_up(phase_remaining_ms(client)));
    }
}

void print_game_status(const struct client *client)
{
    if (client->game.active && !game_self_alive(client)) {
        for (size_t i = 0; i < client->game.player_count; ++i) {
            if (!client->game.role_known[i]) continue;
            const char *name = room_player_name(client, client->game.player_ids[i]);
            show_message(TUI_LOG_SYSTEM, "Role reveal: %s (#%" PRIu32 ") -> %s",
                         name == NULL ? "player" : name, client->game.player_ids[i],
                         role_name(client->game.revealed_roles[i]));
        }
    }
    if (tui_is_active()) {
        tui_log(TUI_LOG_SYSTEM, "Status refreshed");
        refresh_tui(client);
        return;
    }
    if (client->rich_terminal) {
        print_rule(client, "STATUS", ANSI_CYAN);
        printf("  Player : ");
        set_style(client, ANSI_BOLD);
        print_name(client->username);
        set_style(client, ANSI_RESET);
        printf("\n  Room   : %s", client->room.id == 0 ? "Lobby" : "Joined");
        if (client->room.id != 0) {
            printf(" #%" PRIu32 "%s", client->room.id,
                   client->room.self_id == client->room.host_id ? " (Host)" : "");
        }
        putchar('\n');
        if (!client->game.active) {
            puts("  Game   : Waiting");
            return;
        }
        if (client->game.over) {
            printf("  Game over: %s\n", winner_name(client->game.winner));
            return;
        }
        printf("  Role   : %s\n", role_name(client->game.role));
        printf("  Phase  : %s\n", phase_name(client->game.phase));
        print_time_left(client);
        puts("\n  ID   PLAYER                         STATE");
        puts("  ---- ------------------------------ --------");
        for (size_t i = 0; i < client->game.player_count; ++i) {
            uint32_t id = client->game.player_ids[i];
            printf("  %-4" PRIu32 " ", id);
            const char *name = room_player_name(client, id);
            if (name != NULL) {
                print_name(name);
            } else {
                printf("player #%" PRIu32, id);
            }
            if (id == client->room.self_id) fputs(" [YOU]", stdout);
            if (id == client->room.host_id) fputs(" [HOST]", stdout);
            fputs("\t", stdout);
            set_style(client, client->game.alive[i] ? ANSI_GREEN : ANSI_DIM);
            puts(client->game.alive[i] ? "ALIVE" : "DEAD");
            set_style(client, ANSI_RESET);
        }
        return;
    }
    if (!client->game.active) {
        puts(client->room.id == 0 ? "You are in the lobby" : "You are in a room");
        return;
    }
    if (client->game.over) {
        printf("Game over: %s\n", winner_name(client->game.winner));
        return;
    }
    printf("Role: %s | Phase: %s | ", role_name(client->game.role),
           phase_name(client->game.phase));
    print_time_left(client);
    fputs("Players alive:", stdout);
    for (size_t i = 0; i < client->game.player_count; ++i) {
        if (client->game.alive[i]) {
            fputs(" ", stdout);
            print_player_id(client, client->game.player_ids[i]);
        }
    }
    putchar('\n');
}
