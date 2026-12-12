#ifndef WEREWOLF_CLIENT_INTERNAL_H
#define WEREWOLF_CLIENT_INTERNAL_H

#include "client/tui.h"
#include "client/lobby.h"
#include "protocol.h"

enum {
    MAX_COMMAND = PROTOCOL_MAX_CHAT_BYTES + 16,
    PING_INTERVAL_MS = 5000,
    PONG_TIMEOUT_MS = 15000,
    CLOCK_SAMPLE_COUNT = 3
};

struct player {
    uint32_t id;
    char name[PROTOCOL_MAX_USERNAME + 1];
};

struct room_view {
    uint32_t id;
    uint32_t host_id;
    uint32_t self_id;
    uint8_t count;
    uint16_t night_sec;
    uint16_t discuss_sec;
    uint16_t vote_sec;
    struct player players[PROTOCOL_MAX_PLAYERS];
};

struct game_view {
    bool active;
    bool over;
    enum protocol_role role;
    enum protocol_phase phase;
    enum protocol_faction winner;
    uint64_t deadline_ms;
    uint8_t player_count;
    uint32_t player_ids[PROTOCOL_MAX_PLAYERS];
    bool alive[PROTOCOL_MAX_PLAYERS];
    bool role_known[PROTOCOL_MAX_PLAYERS];
    enum protocol_role revealed_roles[PROTOCOL_MAX_PLAYERS];
    bool roles_revealed;
    uint8_t wolf_count;
    uint32_t wolf_ids[PROTOCOL_MAX_PLAYERS];
};

struct ping_request {
    uint32_t id;
    uint64_t sent_ms;
};

struct clock_sample {
    uint64_t client_midpoint_ms;
    uint64_t server_ms;
    uint64_t rtt_ms;
};

struct heartbeat {
    bool unavailable;
    uint64_t next_ping_ms;
    uint64_t last_pong_ms;
    struct ping_request pings[PONG_TIMEOUT_MS / PING_INTERVAL_MS];
    size_t ping_index;
    struct clock_sample samples[CLOCK_SAMPLE_COUNT];
    size_t sample_count;
    size_t sample_index;
};

struct client {
    const char *username;
    bool rich_terminal;
    struct room_view room;
    struct game_view game;
    struct heartbeat heartbeat;
    uint64_t now_ms;
    uint8_t input[PROTOCOL_MAX_FRAME];
    uint8_t output[PROTOCOL_MAX_FRAME];
    size_t received;
    size_t queued;
    size_t sent;
    uint32_t last_request_id;
    uint32_t pending_request_id;
    uint8_t pending_type;
    char command[MAX_COMMAND];
    size_t command_length;
    bool command_too_long;
};

#define ANSI_RESET   "\x1b[0m"
#define ANSI_BOLD    "\x1b[1m"
#define ANSI_DIM     "\x1b[2m"
#define ANSI_RED     "\x1b[31m"
#define ANSI_GREEN   "\x1b[32m"
#define ANSI_YELLOW  "\x1b[33m"
#define ANSI_BLUE    "\x1b[34m"
#define ANSI_MAGENTA "\x1b[35m"
#define ANSI_CYAN    "\x1b[36m"

// commands.c
void print_commands(const struct client *client);
int read_command(struct client *client);
int read_tui_command(struct client *client);

// connection.c
bool update_clock(struct client *client);
uint64_t phase_remaining_ms(const struct client *client);
uint64_t seconds_rounded_up(uint64_t milliseconds);
bool prepare_heartbeat(struct client *client, int *timeout);
bool queue_request(struct client *client, uint8_t type,
                   const uint8_t *body, size_t length);
const char *read_server(int fd, struct client *client);
bool write_request(int fd, struct client *client);

// display.c
const char *request_error_message(uint8_t status);
void show_message(enum tui_log_kind kind, const char *format, ...);
void set_style(const struct client *client, const char *style);
void print_rule(const struct client *client, const char *title, const char *color);
void prompt(const struct client *client);
void print_name(const char *name);
void refresh_tui(const struct client *client);
void print_player_id(const struct client *client, uint32_t player_id);
const char *role_name(enum protocol_role role);
const char *phase_name(enum protocol_phase phase);
const char *winner_name(enum protocol_faction winner);
void print_game_status(const struct client *client);

// game.c
bool game_self_alive(const struct client *client);
bool game_push_type(uint8_t type);
bool handle_game_push(struct client *client, const struct message_header *header);

// lobby.c
const char *room_player_name(const struct client *client, uint32_t player_id);
bool handle_message(struct client *client, const struct message_header *header);

#endif
