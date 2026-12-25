/* Stand-in for a host without mtdev: every panel is then read as single touch. */
#ifndef MTDEV_STUB_H
#define MTDEV_STUB_H

#include <stddef.h>
#include <linux/input.h>

#define TP_TEST_NO_MTDEV

struct mtdev;

static inline struct mtdev *mtdev_new_open(int fd)
{
	(void) fd;
	return NULL;
}

static inline void mtdev_close_delete(struct mtdev *dev)
{
	(void) dev;
}

static inline int mtdev_idle(struct mtdev *dev, int fd, int ms)
{
	(void) dev;
	(void) fd;
	(void) ms;
	return 1;
}

static inline int mtdev_get(struct mtdev *dev, int fd, struct input_event *ev, int max)
{
	(void) dev;
	(void) fd;
	(void) ev;
	(void) max;
	return 0;
}

#endif
