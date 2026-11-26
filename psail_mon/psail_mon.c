/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

/* HLOS daemon for PSAIL profile requests through LRMC/PIL-RM. */

#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <lrmc.h>
#include <pil_devctls.h>

#define LRMC_CONNECTION_TIMEOUT 5
#ifndef PSAIL_MON_RUNTIME_DIR
#define PSAIL_MON_RUNTIME_DIR "/run/psail-mon"
#endif

#ifndef PSAIL_MON_SOCKET_PATH
#define PSAIL_MON_SOCKET_PATH PSAIL_MON_RUNTIME_DIR "/control.sock"
#endif
#define PSAIL_MON_LOCK_PATH PSAIL_MON_RUNTIME_DIR "/psail-mon.lock"
#define PSAIL_MON_COMMAND_SIZE 64
#define PSAIL_MON_RESPONSE_SIZE 160
#define PSAIL_MON_BACKLOG 4

static volatile sig_atomic_t keep_running = 1;
static char requested_profile[8] = "default";
static char transport_status[16] = "not-sent";
static time_t daemon_epoch;

static void handle_signal(int signal_number)
{
    (void)signal_number;
    keep_running = 0;
}

static int prepare_runtime_directory(void)
{
    if (mkdir(PSAIL_MON_RUNTIME_DIR, 0750) != 0 && errno != EEXIST) {
        return -1;
    }
    if (chmod(PSAIL_MON_RUNTIME_DIR, 0750) != 0) {
        return -1;
    }

    return 0;
}

static int acquire_instance_lock(void)
{
    int lock_fd;
    int lock_error;

    if (prepare_runtime_directory() != 0) {
        return -1;
    }

    lock_fd = open(PSAIL_MON_LOCK_PATH, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        return -1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        lock_error = errno;
        close(lock_fd);
        errno = lock_error;
        return -1;
    }

    return lock_fd;
}

/* Send a validated PSAIL profile to AOP through LRMC. */
static int send_profile(const char *profile)
{
    lrmc_t connection = NULL;
    lrmc_send_msg_t send_message;
    lrmc_recv_resp_t receive_message;
    struct pil_qmp_msg qmp_message;
    int response = 0;
    int result;

    if (strcmp(profile, "none") != 0 && strcmp(profile, "default") != 0) {
        errno = EINVAL;
        return -1;
    }

    /* Keep this payload aligned with the AOP PSAIL protocol. */
    memset(&qmp_message, 0, sizeof(qmp_message));
    qmp_message.mcmd = DCMD_AOP_QMP_SEND_MSG;
    result = snprintf(qmp_message.msg, sizeof(qmp_message.msg),
                      "{class: pasil_mon, res: %s}", profile);
    if (result < 0 || (size_t)result >= sizeof(qmp_message.msg)) {
        errno = EMSGSIZE;
        return -1;
    }
    qmp_message.nbytes = result + 1;

    connection = lrmc_connect(PIL_MQ_NAME, (void *)LRMC_CONNECTION_TIMEOUT, 0);
    if (connection == NULL) {
        return -1;
    }

    send_message.msg = (char *)&qmp_message;
    send_message.len = sizeof(qmp_message);
    receive_message.msg = (char *)&response;
    receive_message.len = sizeof(response);

    result = lrmc_send_sync(connection, &send_message, &receive_message, 0);
    lrmc_disconnect(connection, 0);
    if (result != 0) {
        errno = EIO;
        return -1;
    }

    return 0;
}

static void trim_command(char *command)
{
    char *start = command;
    char *end;

    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != command) {
        memmove(command, start, strlen(start) + 1U);
    }

    end = command + strlen(command);
    while (end > command && isspace((unsigned char)end[-1])) {
        *--end = '\0';
    }
}

static int peer_is_allowed(int client_fd)
{
    struct ucred credentials;
    socklen_t length = sizeof(credentials);

    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0) {
        return 0;
    }

    return credentials.uid == 0;
}

static void write_response(int client_fd, const char *response)
{
    size_t response_length = strlen(response);

    while (response_length > 0U) {
        ssize_t written = write(client_fd, response, response_length);
        if (written <= 0) {
            return;
        }
        response += written;
        response_length -= (size_t)written;
    }
}

/* Authenticate a client and dispatch status or profile commands. */
static void handle_client(int client_fd)
{
    char command[PSAIL_MON_COMMAND_SIZE] = { 0 };
    char response[PSAIL_MON_RESPONSE_SIZE];
    ssize_t received;

    if (!peer_is_allowed(client_fd)) {
        write_response(client_fd, "ERR authorization=denied\n");
        syslog(LOG_WARNING, "rejected PSAIL monitor request from unauthorized peer");
        return;
    }

    received = read(client_fd, command, sizeof(command) - 1U);
    if (received <= 0) {
        return;
    }
    command[received] = '\0';
    trim_command(command);

    if (strcmp(command, "status") == 0) {
        (void)snprintf(response, sizeof(response),
                       "OK requested=%s transport=%s daemon_epoch=%lld applied=unknown\n",
                       requested_profile, transport_status, (long long)daemon_epoch);
        write_response(client_fd, response);
        return;
    }

    const char *profile = NULL;

    if (strcmp(command, "set none") == 0) {
        profile = "none";
    } else if (strcmp(command, "set default") == 0) {
        profile = "default";
    }

    if (profile != NULL) {
        if (send_profile(profile) == 0) {
            if (strcmp(profile, "none") == 0) {
                memcpy(requested_profile, "none", sizeof("none"));
            } else {
                memcpy(requested_profile, "default", sizeof("default"));
            }
            (void)snprintf(transport_status, sizeof(transport_status), "delivered");
            (void)snprintf(response, sizeof(response),
                           "OK requested=%s transport=delivered daemon_epoch=%lld applied=unknown\n",
                           requested_profile, (long long)daemon_epoch);
            syslog(LOG_NOTICE, "PSAIL monitor profile request delivered: %s", profile);
            write_response(client_fd, response);
            return;
        }

        (void)snprintf(transport_status, sizeof(transport_status), "failed");
        (void)snprintf(response, sizeof(response), "ERR transport=failed errno=%d\n", errno);
        syslog(LOG_ERR, "PSAIL monitor profile request failed: %s errno=%d", profile, errno);
        write_response(client_fd, response);
        return;
    }

    write_response(client_fd, "ERR command=unsupported\n");
    syslog(LOG_WARNING, "rejected unsupported PSAIL monitor command");
}

/* Create, secure, bind, and listen on the local control socket. */
static int create_server_socket(void)
{
    struct sockaddr_un address;
    int server_fd;

    if (prepare_runtime_directory() != 0) {
        return -1;
    }

    server_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server_fd < 0) {
        return -1;
    }

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    (void)snprintf(address.sun_path, sizeof(address.sun_path), "%s", PSAIL_MON_SOCKET_PATH);
    (void)unlink(PSAIL_MON_SOCKET_PATH);
    if (bind(server_fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        close(server_fd);
        return -1;
    }
    if (chmod(PSAIL_MON_SOCKET_PATH, 0600) != 0 || listen(server_fd, PSAIL_MON_BACKLOG) != 0) {
        close(server_fd);
        (void)unlink(PSAIL_MON_SOCKET_PATH);
        return -1;
    }

    return server_fd;
}

/* Start the daemon and process control-socket clients until shutdown. */
int main(void)
{
    struct sigaction action;
    int instance_lock_fd;
    int server_fd;

    openlog("psail-mon", LOG_PID, LOG_DAEMON);
    daemon_epoch = time(NULL);
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    (void)sigaction(SIGINT, &action, NULL);
    (void)sigaction(SIGTERM, &action, NULL);

    instance_lock_fd = acquire_instance_lock();
    if (instance_lock_fd < 0) {
        syslog(LOG_ERR, "another PSAIL monitor service instance owns the control socket: errno=%d", errno);
        closelog();
        return EXIT_FAILURE;
    }

    server_fd = create_server_socket();
    if (server_fd < 0) {
        syslog(LOG_ERR, "failed to create PSAIL monitor control socket: errno=%d", errno);
        close(instance_lock_fd);
        closelog();
        return EXIT_FAILURE;
    }

    syslog(LOG_NOTICE, "PSAIL monitor control service started");
    while (keep_running != 0) {
        struct pollfd poll_fd = { .fd = server_fd, .events = POLLIN, .revents = 0 };
        int poll_result = poll(&poll_fd, 1U, 1000);

        if (poll_result < 0) {
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "PSAIL monitor socket poll failed: errno=%d", errno);
            break;
        }
        if (poll_result == 0 || (poll_fd.revents & POLLIN) == 0) {
            continue;
        }

        int client_fd = accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client_fd >= 0) {
            handle_client(client_fd);
            close(client_fd);
        }
    }

    close(server_fd);
    (void)unlink(PSAIL_MON_SOCKET_PATH);
    close(instance_lock_fd);
    syslog(LOG_NOTICE, "PSAIL monitor control service stopped");
    closelog();
    return EXIT_SUCCESS;
}
