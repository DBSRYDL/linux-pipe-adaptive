// SPDX-License-Identifier: GPL-2.0
/* Flush the guest serial console before rebooting into QEMU -no-reboot. */
#include <errno.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

int main(void)
{
	int ret;

	do {
		ret = tcdrain(STDOUT_FILENO);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		perror("console drain");
		return 1;
	}
	return 0;
}
