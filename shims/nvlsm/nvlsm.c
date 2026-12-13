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
 *
 * The one way the real one fails that a guest image can cause is kept: it
 * exits when its options file, or a file that one names, cannot be read. An
 * image that puts those files where the options file does not point then
 * fails here as it would with the real subnet manager.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void need(const char *what, const char *path)
{
	if (access(path, R_OK) == 0)
		return;
	fprintf(stderr, "nvlsm: %s %s cannot be read\n", what, path);
	exit(1);
}

/*
 * The options file is OpenSM's: a name, white space, a value. Only the two
 * options that name another file matter here. The plugin's own file is given
 * inside its option string, after --config_file.
 */
static void read_options(const char *path)
{
	char line[1024], *name, *value, *file;
	FILE *f = fopen(path, "r");

	if (!f)
		need("options file", path);
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		name = line + strspn(line, " \t");
		if (*name == '#' || !*name)
			continue;
		value = name + strcspn(name, " \t");
		if (!*value)
			continue;
		*value++ = '\0';
		value += strspn(value, " \t");

		if (!strcmp(name, "device_configuration_file")) {
			need("device configuration file", value);
		} else if (strstr(name, "plugin_options")) {
			file = strstr(value, "--config_file");
			if (!file)
				continue;
			file += strlen("--config_file");
			file += strspn(file, " \t=");
			file[strcspn(file, " \t\"'")] = '\0';
			need("plugin configuration file", file);
		}
	}
	fclose(f);
}

int main(int argc, char **argv)
{
	const char *guid = "none";
	int opt;

	while ((opt = getopt(argc, argv, "F:g:f:")) != -1) {
		if (opt == 'g')
			guid = optarg;
		else if (opt == 'F')
			read_options(optarg);
	}
	printf("nvlsm: stand-in on port %s\n", guid);
	fflush(stdout);

	for (;;)
		pause();
}
