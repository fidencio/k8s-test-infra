/*
 * Copyright 2026 NVIDIA CORPORATION
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Stands in for nvlsm, the subnet manager of an NVLink fabric that is reached
 * through ConnectX functions. The guest's init starts it before Fabric
 * Manager and fails the boot if it has exited with an error by the time it
 * checks. There is no subnet to manage, so this takes the real one's options
 * and stays alive.
 */

#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *guid = "none";
	int opt;

	while ((opt = getopt(argc, argv, "F:g:f:")) != -1)
		if (opt == 'g')
			guid = optarg;
	printf("nvlsm: stand-in on port %s\n", guid);
	fflush(stdout);

	for (;;)
		pause();
}
