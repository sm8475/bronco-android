// SPDX-License-Identifier: Apache-2.0
/*
 * bt-set-addr INDEX AA:BB:CC:DD:EE:FF
 *
 * The WCN6855 NVM carries no valid public address, so the kernel keeps hci0
 * unconfigured. This sends the mgmt "Set Public Address" command, which is what
 * `btmgmt public-addr` does; the address is not stored in the controller.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define BTPROTO_HCI			1
#define HCI_DEV_NONE			0xffff
#define HCI_CHANNEL_CONTROL		3
#define MGMT_OP_SET_PUBLIC_ADDRESS	0x0039
#define MGMT_EV_CMD_COMPLETE		0x0001
#define MGMT_EV_CMD_STATUS		0x0002

int main(int argc, char **argv)
{
	struct { uint16_t family, dev, channel; } sa = { AF_BLUETOOTH, HCI_DEV_NONE, HCI_CHANNEL_CONTROL };
	/* Little endian: opcode, controller index, length, address from the last byte. */
	uint8_t msg[12] = { MGMT_OP_SET_PUBLIC_ADDRESS, 0, 0, 0, 6, 0 }, ev[64];
	unsigned int index, a[6];
	int end = 0, fd, i;

	if (argc != 3 || sscanf(argv[1], "%u%n", &index, &end) != 1 || argv[1][end] || index > 15)
		return 2;
	end = 0;
	if (sscanf(argv[2], "%2x:%2x:%2x:%2x:%2x:%2x%n", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5], &end) != 6 ||
	    end != 17 || argv[2][end])
		return 2;
	msg[2] = index;
	for (i = 0; i < 6; i++)
		msg[11 - i] = a[i];

	fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		return 3;
	if (write(fd, msg, sizeof(msg)) != sizeof(msg))
		return 4;
	for (;;) {
		ssize_t n = read(fd, ev, sizeof(ev));

		if (n < 0)
			return 5;
		/* event, index, length, then opcode and status */
		if (n >= 9 && (ev[0] == MGMT_EV_CMD_COMPLETE || ev[0] == MGMT_EV_CMD_STATUS) && !ev[1] &&
		    ev[6] == MGMT_OP_SET_PUBLIC_ADDRESS && !ev[7])
			return ev[8] ? 16 + ev[8] : 0;	/* mgmt status */
	}
}
