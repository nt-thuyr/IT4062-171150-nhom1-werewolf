#include "client_internal.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

void print_commands(const struct client *client)
{
    if (tui_is_active()) {
        tui_log(TUI_LOG_SYSTEM, "Lobby: list | create <name> <5-12> | join <room_id>");
        tui_log(TUI_LOG_SYSTEM, "Room: invite <username> | kick <player_id> | leave | start");
        tui_log(TUI_LOG_SYSTEM, "Game: act <player_id> | chat <text> | vote <player_id|0> | skip (debug host)");
        tui_log(TUI_LOG_SYSTEM, "Room settings: settings [<night> <discuss> <vote>]");
        tui_log(TUI_LOG_SYSTEM, "Info: status | help");
        return;
    }
    if (client->rich_terminal) {
        print_rule(client, "COMMANDS", ANSI_BLUE);
        puts("  Lobby : list | create <name> <5-12> | join <room_id>");
        puts("          invite <username> | kick <player_id> | leave | start");
        puts("  Game  : act <player_id> | chat <text> | vote <player_id|0> | skip (debug host)");
        puts("  Room  : settings [<night> <discuss> <vote>]");
        puts("  Info  : status | help");
        return;
    }
    puts("Commands: list | create <name> <5-12> | join <room_id> | "
         "invite <username> | kick <player_id> | leave | start | "
         "settings [<night> <discuss> <vote>] | act <player_id> | chat <text> | "
         "vote <player_id|0> | skip (debug host) | status | help");
}

static bool parse_number(const char *text, uint32_t *value)
{
    if (text == NULL || text[0] < '0' || text[0] > '9') {
        return false;
    }
    char *end;
    errno = 0;
    unsigned long number = strtoul(text, &end, 10);
    if (errno != 0 || *end != '\0' || number == 0 || number > UINT32_MAX) {
        return false;
    }
    *value = (uint32_t)number;
    return true;
}

static bool parse_vote_target(const char *text, uint32_t *value)
{
    if (text == NULL || text[0] < '0' || text[0] > '9') {
        return false;
    }
    char *end;
    errno = 0;
    unsigned long number = strtoul(text, &end, 10);
    if (errno != 0 || *end != '\0' || number > UINT32_MAX) {
        return false;
    }
    *value = (uint32_t)number;
    return true;
}

// Đổi lệnh terminal thành yêu cầu có request_id riêng.
static void queue_command(struct client *client)
{
    if (client->pending_type != 0 || client->sent < client->queued) {
        show_message(TUI_LOG_ERROR, "Wait for the current request");
        return;
    }
    uint8_t *body = client->output + PROTOCOL_HEADER_SIZE;
    uint8_t type;
    size_t length = 0;
    char *command = client->command;
    while (*command != '\0' && isspace((unsigned char)*command)) {
        ++command;
    }
    if (*command == '\0') {
        prompt(client);
        return;
    }
    char *argument = command;
    while (*argument != '\0' && !isspace((unsigned char)*argument)) {
        ++argument;
    }
    if (*argument != '\0') {
        *argument++ = '\0';
        // Preserve the full invite name after the command separator.
        while (strcmp(command, "invite") != 0 && *argument != '\0' && isspace((unsigned char)*argument)) {
            ++argument;
        }
    }

    if (strcmp(command, "help") == 0 && argument[0] == '\0') {
        print_commands(client);
        prompt(client);
        return;
    }
    if (strcmp(command, "status") == 0 && argument[0] == '\0') {
        print_game_status(client);
        prompt(client);
        return;
    }

    if (strcmp(command, "settings") == 0 && argument[0] == '\0') {
        if (client->room.id == 0) {
            show_message(TUI_LOG_ERROR, "Join or create a room first");
        } else {
            show_message(TUI_LOG_SYSTEM, "Night %u s | Discussion %u s | Vote %u s",
                         (unsigned)client->room.night_sec,
                         (unsigned)client->room.discuss_sec,
                         (unsigned)client->room.vote_sec);
        }
        prompt(client);
        return;
    }

    if (strcmp(command, "skip") == 0 && argument[0] == '\0') {
        if (!queue_request(client, MSG_DEBUG_SKIP_REQ, NULL, 0)) {
            show_message(TUI_LOG_ERROR, "Could not queue skip request");
            prompt(client);
        }
        return;
    }

    if (client->game.active && !client->game.over &&
        (strcmp(command, "leave") != 0 || argument[0] != '\0')) {
        if (strcmp(command, "chat") == 0 && argument[0] != '\0') {
            uint8_t scope;
            if (!game_self_alive(client)) {
                scope = PROTOCOL_CHAT_DEAD;
            } else if (client->game.phase == PROTOCOL_PHASE_DAY_DISCUSS) {
                scope = PROTOCOL_CHAT_VILLAGE;
            } else if (client->game.phase == PROTOCOL_PHASE_NIGHT &&
                       client->game.role == PROTOCOL_ROLE_WEREWOLF) {
                scope = PROTOCOL_CHAT_WEREWOLF;
            } else {
                show_message(TUI_LOG_ERROR, "Chat is not available in this phase");
                prompt(client);
                return;
            }
            size_t text_length = strlen(argument);
            if (text_length > PROTOCOL_MAX_CHAT_BYTES ||
                memchr(argument, '\0', text_length) != NULL) {
                show_message(TUI_LOG_ERROR, "Chat message is too long or invalid");
                prompt(client);
                return;
            }
            body[0] = scope;
            memcpy(body + 1, argument, text_length);
            if (!queue_request(client, MSG_CHAT_MSG, body, 1 + text_length)) {
                show_message(TUI_LOG_ERROR, "Could not queue chat message");
                prompt(client);
            }
            return;
        }
        if (strcmp(command, "act") == 0) {
            uint32_t target_id;
            if (!game_self_alive(client)) {
                show_message(TUI_LOG_ERROR, "Dead players can only observe");
            } else if (client->game.phase != PROTOCOL_PHASE_NIGHT) {
                show_message(TUI_LOG_ERROR, "Night actions are only available at night");
            } else if (!parse_number(argument, &target_id)) {
                show_message(TUI_LOG_ERROR, "Usage: act <player_id>");
            } else {
                protocol_put_u32(body, target_id);
                if (!queue_request(client, MSG_NIGHT_ACTION_REQ, body, 4)) {
                    show_message(TUI_LOG_ERROR, "Could not queue night action");
                }
            }
            if (client->pending_type == 0) {
                prompt(client);
            }
            return;
        }
        if (strcmp(command, "vote") == 0) {
            uint32_t target_id;
            if (!game_self_alive(client)) {
                show_message(TUI_LOG_ERROR, "Dead players can only observe");
            } else if (client->game.phase != PROTOCOL_PHASE_DAY_VOTE) {
                show_message(TUI_LOG_ERROR, "Voting is only available during the vote phase");
            } else if (!parse_vote_target(argument, &target_id)) {
                show_message(TUI_LOG_ERROR, "Usage: vote <player_id|0>");
            } else {
                protocol_put_u32(body, target_id);
                if (!queue_request(client, MSG_DAY_VOTE_REQ, body, 4)) {
                    show_message(TUI_LOG_ERROR, "Could not queue vote");
                }
            }
            if (client->pending_type == 0) {
                prompt(client);
            }
            return;
        }
        show_message(TUI_LOG_ERROR,
                     "Available during a game: act, chat, vote, leave, status, help");
        prompt(client);
        return;
    }

    uint32_t number;
    if (strcmp(command, "invite") == 0) {
        if (*argument == '\0' || strlen(argument) > PROTOCOL_MAX_USERNAME) {
            show_message(TUI_LOG_ERROR, "Usage: invite <username>");
        } else if (queue_request(client, MSG_INVITE_REQ, body, protocol_put_name(body, argument))) {
            return;
        } else {
            show_message(TUI_LOG_ERROR, "Could not queue invitation");
        }
        prompt(client);
        return;
    }
    char *argument_copy = argument;
    char *first = strtok(argument_copy, " \t\r");
    char *second = strtok(NULL, " \t\r");
    if (strcmp(command, "list") == 0 && first == NULL) {
        type = MSG_ROOM_LIST_REQ;
    } else if (strcmp(command, "create") == 0 && first != NULL &&
               strlen(first) <= PROTOCOL_MAX_NAME &&
               parse_number(second, &number) &&
               number >= PROTOCOL_MIN_PLAYERS && number <= PROTOCOL_MAX_PLAYERS &&
               strtok(NULL, " \t\r") == NULL) {
        type = MSG_CREATE_ROOM_REQ;
        length = protocol_put_name(body, first);
        body[length++] = (uint8_t)number;
    } else if (strcmp(command, "join") == 0 && parse_number(first, &number) &&
               second == NULL) {
        type = MSG_JOIN_ROOM_REQ;
        protocol_put_u32(body, number);
        length = 4;
    } else if (strcmp(command, "kick") == 0 && parse_number(first, &number) &&
               second == NULL) {
        type = MSG_KICK_REQ;
        protocol_put_u32(body, number);
        length = 4;
    } else if (strcmp(command, "leave") == 0 && first == NULL) {
        type = MSG_LEAVE_ROOM_REQ;
    } else if (strcmp(command, "settings") == 0) {
        char *third = strtok(NULL, " \t\r");
        uint32_t seconds[3];
        if (!parse_number(first, &seconds[0]) || !parse_number(second, &seconds[1]) ||
            !parse_number(third, &seconds[2]) || strtok(NULL, " \t\r") != NULL) {
            show_message(TUI_LOG_ERROR, "Usage: settings <night> <discuss> <vote>");
            prompt(client);
            return;
        }
        for (size_t i = 0; i < 3; ++i) {
            if (seconds[i] < PROTOCOL_MIN_PHASE_SEC || seconds[i] > PROTOCOL_MAX_PHASE_SEC) {
                show_message(TUI_LOG_ERROR, "Each phase must last %d to %d seconds",
                             PROTOCOL_MIN_PHASE_SEC, PROTOCOL_MAX_PHASE_SEC);
                prompt(client);
                return;
            }
            protocol_put_u16(body + 2 * i, (uint16_t)seconds[i]);
        }
        type = MSG_ROOM_SETTINGS_REQ;
        length = 6;
    } else if (strcmp(command, "start") == 0 && first == NULL) {
        if (client->room.id == 0) {
            show_message(TUI_LOG_ERROR, "Join or create a room first");
            prompt(client);
            return;
        }
        if (client->room.self_id != client->room.host_id) {
            show_message(TUI_LOG_ERROR, "Only the host can start the game");
            prompt(client);
            return;
        }
        type = MSG_START_GAME_REQ;
    } else {
        print_commands(client);
        prompt(client);
        return;
    }

    if (!queue_request(client, type, body, length)) {
        show_message(TUI_LOG_ERROR, "Could not queue request");
        prompt(client);
    }
}

int read_command(struct client *client)
{
    char ch;
    ssize_t count = read(STDIN_FILENO, &ch, 1);
    if (count < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
            return 1;
        }
        perror("read");
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    if (ch == '\n') {
        if (client->command_too_long) {
            puts("Invalid command line");
            prompt(client);
        } else {
            client->command[client->command_length] = '\0';
            queue_command(client);
        }
        client->command_length = 0;
        client->command_too_long = false;
    } else if (ch == '\0' || client->command_length == sizeof client->command - 1) {
        client->command_too_long = true;
    } else if (!client->command_too_long) {
        client->command[client->command_length++] = ch;
    }
    return 1;
}

static void remove_last_utf8_character(char *text, size_t *length)
{
    if (*length == 0) return;
    --*length;
    while (*length != 0 &&
           ((unsigned char)text[*length] & 0xc0) == 0x80) {
        --*length;
    }
    text[*length] = '\0';
}

int read_tui_command(struct client *client)
{
    for (;;) {
        wchar_t character = 0;
        enum tui_key key = tui_read_key(&character);
        if (key == TUI_KEY_NONE) break;
        if (key == TUI_KEY_EOF) return 0;
        if (key == TUI_KEY_REDRAW) {
            refresh_tui(client);
            continue;
        }
        if (key == TUI_KEY_BACKSPACE) {
            remove_last_utf8_character(client->command, &client->command_length);
            client->command_too_long = false;
            refresh_tui(client);
            continue;
        }
        if (key == TUI_KEY_ENTER) {
            if (client->command_too_long) {
                show_message(TUI_LOG_ERROR, "Invalid command line");
            } else {
                client->command[client->command_length] = '\0';
                queue_command(client);
            }
            client->command_length = 0;
            client->command[0] = '\0';
            client->command_too_long = false;
            refresh_tui(client);
            continue;
        }
        if (key == TUI_KEY_CHARACTER) {
            char bytes[MB_LEN_MAX];
            mbstate_t state = {0};
            size_t count = wcrtomb(bytes, character, &state);
            if (count == (size_t)-1 ||
                count > sizeof client->command - 1 - client->command_length) {
                client->command_too_long = true;
            } else {
                memcpy(client->command + client->command_length, bytes, count);
                client->command_length += count;
                client->command[client->command_length] = '\0';
            }
            refresh_tui(client);
        }
    }
    return 1;
}
