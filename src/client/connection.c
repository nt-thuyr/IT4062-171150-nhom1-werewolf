#define _POSIX_C_SOURCE 200809L

#include "client_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

enum {
    CLIENT_PING_TYPE = 0xF0,
    CLIENT_PONG_TYPE = 0xF1,
    HEARTBEAT_BODY_SIZE = 16
};

bool update_clock(struct client *client)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        perror("clock_gettime");
        return false;
    }
    client->now_ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    return true;
}

uint64_t phase_remaining_ms(const struct client *client)
{
    const struct heartbeat *heartbeat = &client->heartbeat;
    if (client->game.phase == 0 || heartbeat->sample_count == 0) {
        return 0;
    }
    size_t newest = (heartbeat->sample_index + CLOCK_SAMPLE_COUNT - 1) % CLOCK_SAMPLE_COUNT;
    const struct clock_sample *best = &heartbeat->samples[newest];
    for (size_t i = 1; i < heartbeat->sample_count; ++i) {
        size_t index = (newest + CLOCK_SAMPLE_COUNT - i) % CLOCK_SAMPLE_COUNT;
        if (heartbeat->samples[index].rtt_ms < best->rtt_ms) {
            best = &heartbeat->samples[index];
        }
    }

    // The two timestamps describe the same instant on different clocks.
    if (client->game.deadline_ms <= best->server_ms) {
        return 0;
    }
    uint64_t remaining = client->game.deadline_ms - best->server_ms;
    uint64_t elapsed = client->now_ms - best->client_midpoint_ms;
    return remaining > elapsed ? remaining - elapsed : 0;
}

uint64_t seconds_rounded_up(uint64_t milliseconds)
{
    return milliseconds / 1000 + (milliseconds % 1000 != 0);
}

static uint32_t next_request_id(struct client *client)
{
    if (++client->last_request_id == 0) {
        ++client->last_request_id;
    }
    return client->last_request_id;
}

static void queue_ping(struct client *client)
{
    struct heartbeat *heartbeat = &client->heartbeat;
    struct ping_request *ping = &heartbeat->pings[heartbeat->ping_index];
    *ping = (struct ping_request){.id = next_request_id(client)};
    struct message_header header = {
        .type = CLIENT_PING_TYPE,
        .length = HEARTBEAT_BODY_SIZE,
        .request_id = ping->id
    };
    protocol_encode_header(client->output, &header);
    protocol_put_u64(client->output + PROTOCOL_HEADER_SIZE + 8, 0);
    client->queued = PROTOCOL_HEADER_SIZE + HEARTBEAT_BODY_SIZE;
    client->sent = 0;
}

bool prepare_heartbeat(struct client *client, int *timeout)
{
    *timeout = -1;
    if (client->heartbeat.unavailable) {
        return true;
    }

    uint64_t pong_deadline = client->heartbeat.last_pong_ms + PONG_TIMEOUT_MS;
    if (client->now_ms >= pong_deadline) {
        return false;
    }
    *timeout = (int)(pong_deadline - client->now_ms);
    if (client->sent == client->queued) {
        if (client->now_ms >= client->heartbeat.next_ping_ms) {
            queue_ping(client);
        } else {
            int until_ping = (int)(client->heartbeat.next_ping_ms - client->now_ms);
            if (until_ping < *timeout) {
                *timeout = until_ping;
            }
        }
    }
    return true;
}

bool queue_request(struct client *client, uint8_t type,
                   const uint8_t *body, size_t length)
{
    if (client->pending_type != 0 || client->sent < client->queued ||
        length > PROTOCOL_MAX_BODY) {
        return false;
    }
    if (length != 0 && body != client->output + PROTOCOL_HEADER_SIZE) {
        memmove(client->output + PROTOCOL_HEADER_SIZE, body, length);
    }
    struct message_header header = {
        .type = type,
        .length = (uint16_t)length,
        .request_id = next_request_id(client)
    };
    protocol_encode_header(client->output, &header);
    client->pending_type = type;
    client->pending_request_id = header.request_id;
    client->queued = PROTOCOL_HEADER_SIZE + length;
    client->sent = 0;
    return true;
}

static struct ping_request *find_pending_ping(struct heartbeat *heartbeat, uint32_t id)
{
    if (id != 0) {
        for (size_t i = 0; i < sizeof heartbeat->pings / sizeof heartbeat->pings[0]; ++i) {
            if (heartbeat->pings[i].id == id) {
                return &heartbeat->pings[i];
            }
        }
    }
    return NULL;
}

static bool receive_pong(struct client *client, const struct message_header *header)
{
    struct heartbeat *heartbeat = &client->heartbeat;
    struct ping_request *ping = find_pending_ping(heartbeat, header->request_id);
    const uint8_t *body = client->input + PROTOCOL_HEADER_SIZE;
    if (ping == NULL || header->status != ERR_SUCCESS ||
        header->length != HEARTBEAT_BODY_SIZE || protocol_get_u64(body) != ping->sent_ms) {
        return false;
    }
    uint64_t rtt = client->now_ms - ping->sent_ms;
    heartbeat->samples[heartbeat->sample_index] = (struct clock_sample){
        .client_midpoint_ms = ping->sent_ms + rtt / 2,
        .server_ms = protocol_get_u64(body + 8),
        .rtt_ms = rtt
    };
    heartbeat->sample_index = (heartbeat->sample_index + 1) % CLOCK_SAMPLE_COUNT;
    if (heartbeat->sample_count < CLOCK_SAMPLE_COUNT) {
        ++heartbeat->sample_count;
    }
    heartbeat->unavailable = false;
    heartbeat->last_pong_ms = client->now_ms;
    ping->id = 0;
    return true;
}

const char *read_server(int fd, struct client *client)
{
    struct message_header header;
    size_t target = PROTOCOL_HEADER_SIZE;
    if (client->received >= PROTOCOL_HEADER_SIZE) {
        protocol_decode_header(&header, client->input);
        target += header.length;
    }
    ssize_t count = recv(fd, client->input + client->received,
                         target - client->received, 0);
    if (count <= 0) {
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            return NULL;
        }
        return "Disconnected from server";
    }
    client->received += (size_t)count;
    if (client->received < PROTOCOL_HEADER_SIZE) {
        return NULL;
    }

    protocol_decode_header(&header, client->input);
    if (header.length > PROTOCOL_MAX_BODY) {
        return "Invalid frame from server";
    }
    if (client->received < PROTOCOL_HEADER_SIZE + (size_t)header.length) {
        return NULL;
    }
    if (header.type == CLIENT_PONG_TYPE) {
        client->received = 0;
        return receive_pong(client, &header) ? NULL : "Unexpected heartbeat reply from server";
    }
    if (client->heartbeat.sample_count == 0 && header.type == MSG_RESPONSE &&
        header.status == ERR_INVALID_PAYLOAD && header.length == 0) {
        struct ping_request *ping = find_pending_ping(&client->heartbeat, header.request_id);
        if (ping != NULL) {
            // Older servers reject the heartbeat type. Keep the game connection usable.
            ping->id = 0;
            client->heartbeat.unavailable = true;
            client->received = 0;
            refresh_tui(client);
            return NULL;
        }
    }
    if (!handle_message(client, &header)) {
        return "Unexpected message from server";
    }
    client->received = 0;
    if (tui_is_active()) {
        refresh_tui(client);
    } else if (client->pending_type == 0) {
        prompt(client);
    } else {
        fflush(stdout);
    }
    return NULL;
}

bool write_request(int fd, struct client *client)
{
    bool sending_ping = client->output[0] == CLIENT_PING_TYPE;
    struct heartbeat *heartbeat = &client->heartbeat;
    struct ping_request *ping = &heartbeat->pings[heartbeat->ping_index];
    if (sending_ping && client->sent == 0) {
        ping->sent_ms = client->now_ms;
        protocol_put_u64(client->output + PROTOCOL_HEADER_SIZE, ping->sent_ms);
    }
    ssize_t count = send(fd, client->output + client->sent,
                         client->queued - client->sent, MSG_NOSIGNAL);
    if (count <= 0) {
        return count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK);
    }
    client->sent += (size_t)count;
    if (sending_ping && client->sent == client->queued) {
        size_t ping_count = sizeof heartbeat->pings / sizeof heartbeat->pings[0];
        heartbeat->ping_index = (heartbeat->ping_index + 1) % ping_count;
        heartbeat->next_ping_ms = client->now_ms + PING_INTERVAL_MS;
    }
    return true;
}
