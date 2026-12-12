#ifndef WEREWOLF_SESSION_H
#define WEREWOLF_SESSION_H

#include "protocol.h"

enum {
    MAX_SESSIONS = 64
};

struct room;

struct session {
    uint8_t input[PROTOCOL_MAX_FRAME];
    uint8_t output[2 * PROTOCOL_MAX_FRAME];
    size_t received;
    size_t sent;
    size_t queued;
    int64_t frame_deadline_ms;
    int64_t idle_deadline_ms;
    unsigned consecutive_invalid_payloads;
    bool close_after_reply;
    bool closing;
    uint32_t id;
    char username[PROTOCOL_MAX_USERNAME + 1];
    struct room *room;
};

// Xếp phản hồi vào bộ đệm gửi của phiên.
void session_queue_message(struct session *session, struct message_header header,
                           const uint8_t *body);
void server_log_error(const char *message);
int serve_sessions(int listener, const char *bind_ip, bool debug_enabled);

#endif
