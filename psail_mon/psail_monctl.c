/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

/* CLI client for PSAIL requests through the local psail-mon socket. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef PSAIL_MON_SOCKET_PATH
#define PSAIL_MON_SOCKET_PATH "/run/psail-mon/control.sock"
#endif
#define PSAIL_MON_COMMAND_SIZE 64
#define PSAIL_MON_RESPONSE_SIZE 160

static void print_usage(const char *program)
{
    fprintf(stderr, "Usage: %s status | %s set none|default\n", program, program);
}

/* Validate arguments and build a bounded daemon command. */
static int build_command(int argc, char *argv[], char *command, size_t command_size)
{
    int result;

    if (argc == 2 && strcmp(argv[1], "status") == 0) {
        result = snprintf(command, command_size, "status\n");
    } else if (argc == 3 && strcmp(argv[1], "set") == 0 &&
               (strcmp(argv[2], "none") == 0 || strcmp(argv[2], "default") == 0)) {
        result = snprintf(command, command_size, "set %s\n", argv[2]);
    } else {
        return -1;
    }

    return result >= 0 && (size_t)result < command_size ? 0 : -1;
}

/*
 * Send status or profile request and print the daemon response to stdout.
 */
int main(int argc, char *argv[])
{
    struct sockaddr_un address;
    char command[PSAIL_MON_COMMAND_SIZE];
    char response[PSAIL_MON_RESPONSE_SIZE] = { 0 };
    int socket_fd;
    ssize_t received;

    if (build_command(argc, argv, command, sizeof(command)) != 0) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    socket_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (socket_fd < 0) {
        perror("psail-monctl: socket");
        return EXIT_FAILURE;
    }

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    (void)snprintf(address.sun_path, sizeof(address.sun_path), "%s", PSAIL_MON_SOCKET_PATH);
    if (connect(socket_fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        perror("psail-monctl: connect");
        close(socket_fd);
        return EXIT_FAILURE;
    }

    if (write(socket_fd, command, strlen(command)) < 0) {
        perror("psail-monctl: write");
        close(socket_fd);
        return EXIT_FAILURE;
    }

    received = read(socket_fd, response, sizeof(response) - 1U);
    if (received <= 0) {
        if (received < 0) {
            perror("psail-monctl: read");
        } else {
            fprintf(stderr, "psail-monctl: empty response\n");
        }
        close(socket_fd);
        return EXIT_FAILURE;
    }
    response[received] = '\0';
    fputs(response, stdout);
    close(socket_fd);

    return strncmp(response, "OK ", 3U) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
