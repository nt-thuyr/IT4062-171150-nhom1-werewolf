#include "net_config.h"
#include "server/session.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
    bool debug_enabled = false;
    const char *bind_ip = WEREWOLF_DEFAULT_ADDRESS;
    bool has_bind_ip = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--debug") == 0 && !debug_enabled) {
            debug_enabled = true;
        } else if (argv[i][0] != '-' && !has_bind_ip) {
            bind_ip = argv[i];
            has_bind_ip = true;
        } else {
            fprintf(stderr, "Usage: %s [bind-ipv4] [--debug]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(WEREWOLF_PORT),
    };
    if (inet_pton(AF_INET, bind_ip, &address.sin_addr) != 1) {
        fprintf(stderr, "Invalid IPv4 address: %s\n", bind_ip);
        return EXIT_FAILURE;
    }

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == -1) {
        perror("socket");
        return EXIT_FAILURE;
    }

    int reuse_address = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse_address,
                   sizeof reuse_address) == -1) {
        perror("setsockopt");
        close(listener);
        return EXIT_FAILURE;
    }

    if (bind(listener, (const struct sockaddr *)&address, sizeof address) == -1) {
        perror("bind");
        close(listener);
        return EXIT_FAILURE;
    }

    if (listen(listener, SOMAXCONN) == -1) {
        perror("listen");
        close(listener);
        return EXIT_FAILURE;
    }

    // Chuyển socket lắng nghe cho vòng lặp quản lý phiên.
    int result = serve_sessions(listener, bind_ip, debug_enabled);
    close(listener);
    return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
