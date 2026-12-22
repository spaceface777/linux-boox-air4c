// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * GNOME leaves touch mode when there is a mouse, and ydotool creates one.
 * A tablet mode switch that is on overrides that. The tablet has none, so
 * create one and keep it until we are stopped.
 */
#include <err.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
	const struct uinput_setup setup = {
		.id.bustype = BUS_VIRTUAL,
		.name = "Air4C tablet mode",
	};
	const struct input_event on[] = {
		{ .type = EV_SW, .code = SW_TABLET_MODE, .value = 1 },
		{ .type = EV_SYN, .code = SYN_REPORT },
	};
	int fd = open("/dev/uinput", O_WRONLY);

	if (fd < 0 || ioctl(fd, UI_SET_EVBIT, EV_SW) ||
	    ioctl(fd, UI_SET_SWBIT, SW_TABLET_MODE) ||
	    ioctl(fd, UI_DEV_SETUP, &setup) || ioctl(fd, UI_DEV_CREATE) ||
	    write(fd, on, sizeof(on)) != sizeof(on))
		err(1, "cannot create the switch");
	pause();
}
