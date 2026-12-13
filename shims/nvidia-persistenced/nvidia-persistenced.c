/*
 * Copyright 2026 NVIDIA CORPORATION
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Stands in for nvidia-persistenced on simulated GPUs. The guest's init starts
 * the daemon unconditionally and fails the boot if it exits with an error, and
 * the container toolkit hands its socket to containers when it finds one. So
 * this accepts the real daemon's options, creates the socket and stays alive;
 * there is no device state to keep.
 *
 * The init also holds the boot until it reads the real daemon's "ready" line
 * from syslog, so that exact line is logged once the socket is listening.
 */

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

#define SOCKET_PATH "/var/run/nvidia-persistenced/socket"

int main(void)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		perror("nvidia-persistenced: socket");
		return 1;
	}

	strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
	unlink(SOCKET_PATH);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    chmod(SOCKET_PATH, 0666) < 0 || listen(fd, 8) < 0) {
		perror("nvidia-persistenced: " SOCKET_PATH);
		return 1;
	}

	openlog("nvidia-persistenced", LOG_PID, LOG_DAEMON);
	syslog(LOG_NOTICE, "Local RPC services initialized");

	for (;;)
		pause();
}
