#ifndef WEREWOLF_SESSION_H
#define WEREWOLF_SESSION_H

#include "protocol.h"

enum {
    MAX_SESSIONS = 64,
    MAX_CHAT_PER_SECOND = 5
};

struct room;

struct session {
    uint8_t input[PROTOCOL_MAX_FRAME];
    uint8_t output[2 * PROTOCOL_MAX_FRAME];
    size_t input_size;
    size_t output_offset;
    size_t output_size;

    uint64_t frame_deadline_ms;
    uint64_t idle_deadline_ms;

    uint64_t chat_times_ms[MAX_CHAT_PER_SECOND];
    unsigned chat_count;

    unsigned consecutive_invalid_payloads;
    bool peer_shutdown;      // Client đã ngừng gửi, có thể vẫn còn dữ liệu chưa đọc.
    bool close_after_reply;  // Gửi hết dữ liệu đang chờ rồi đóng kết nối.
    bool closing;            // Đóng ngay, không chờ gửi tiếp.

    uint32_t id;
    char username[PROTOCOL_MAX_USERNAME + 1];
    struct room *room;
};

// Xếp phản hồi hoặc thông báo vào bộ đệm để gửi khi socket sẵn sàng.
void session_queue_message(struct session *session, struct message_header header,
                           const uint8_t *body);
void server_log_error(const char *message);
int serve_sessions(int listener, const char *bind_ip, bool debug_enabled);

#endif
