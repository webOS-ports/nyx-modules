// Copyright (c) 2010-2018 LG Electronics, Inc.
// Copyright (c) 2012 Simon Busch <morphis@gravedo.de>
// Copyright (c) 2018 Christophe Chapuis <chris.chapuis@gmail.com>
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0


#include <assert.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <linux/input.h>
#include <linux/ioctl.h>
#include <linux/fb.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <glib.h>
#include <errno.h>
#include <poll.h>
#include <unistd.h>

#include <mtdev.h>

#include <nyx/nyx_module.h>
#include <nyx/module/nyx_event_touchpanel_internal.h>
#include <nyx/common/nyx_macros.h>
#include <nyx/module/nyx_utils.h>


#include <sys/socket.h>
#include <sys/un.h>
#include <stdbool.h>
#include <dirent.h>
#include <fcntl.h>

#include "touchpanel_gestures.h"
#include "touchpanel_source.h"
#include "touchpanel_wake.h"
#include "msgid.h"
#include "nyx_conf.h"

/* Later versions of nyx_utils.h no longer define this macro */
#undef return_if
#define return_if(condition, args...)                         \
  do {                                                        \
    if (G_UNLIKELY(condition)) {                              \
      return args;                                            \
    }                                                         \
  } while(0)

typedef struct
{
	nyx_device_t _parent;
	nyx_event_touchpanel_t *current_event_ptr;
	int32_t mode;
} touchpanel_device_t;

NYX_DECLARE_MODULE(NYX_DEVICE_TOUCHPANEL, "Touchpanel");

#define MAX_HIDD_EVENTS     (4096 / sizeof(input_event_t))

typedef struct
{
	size_t input_filled;
	size_t input_read;
	input_event_t input[MAX_HIDD_EVENTS];
} event_list_t;

typedef struct
{
	int touchMajor;
	int touchMinor;
	int widthMajor;
	int widthMinor;
	int orientation;
	int posX;
	int posY;
	int tracking_id;
	int previous_tracking_id;
	finger_t *nyx_finger;
} mt_slot_t;
struct mtdev *ts_mtdev = NULL;
/*
 * Maximum number of slots that this driver can handle for multitouch.
 * Since we have 10 fingers, it seems sensible to have a max of 10 slots.
 */
#define MAX_MT_SLOTS    10
mt_slot_t *mt_slots = NULL;


event_list_t touchpanel_event_list;

/* The touchscreen, or the wait for one, see touchpanel_source.h. */
static tp_source_t touchpanel_source = { NULL, NULL, -1, -1, -1 };

/* The panel's own wake gesture, see touchpanel_wake.h. */
static tp_wake_t touchpanel_wake;

/*
 * Hand the wake gesture on as a touch event of its own: one item, with no
 * position and no state, whose gestureKey is KEY_WAKEUP whichever key this
 * driver uses for it. Appended at `at`, an index into the event list; returns
 * the index after it, or `at` if the list is full.
 */
static size_t queue_wake_gesture(const input_event_t *event, size_t at)
{
	input_event_t *out;

	if (at + 3 > MAX_HIDD_EVENTS)
	{
		nyx_error(MSGID_NYX_MOD_TP_WAKE_QUEUE_ERR, 0,
		          "No room to report the wake gesture, dropping it");
		return at;
	}

	out = &touchpanel_event_list.input[at];

	out[0].time = event->time;
	out[0].type = EV_FINGERID;
	out[0].code = 0;
	out[0].value = 0;

	out[1].time = event->time;
	out[1].type = EV_KEY;
	out[1].code = KEY_WAKEUP;
	out[1].value = 1;

	out[2].time = event->time;
	out[2].type = EV_SYN;
	out[2].code = SYN_REPORT;
	out[2].value = 0;

	return at + 3;
}

static void touch_item_reset(nyx_touchpanel_event_item_t *t)
{
	t->finger = 0;
	t->state = NYX_TOUCHPANEL_STATE_UNDEFINED;
	t->x = 0;
	t->y = 0;
	t->gestureKey = -1;
	t->xVelocity = 0;
	t->yVelocity = 0;
	t->weight = (double) NAN;
}

static nyx_event_touchpanel_t *touch_event_create()
{
	nyx_event_touchpanel_t *event_ptr;
	event_ptr =
	    (nyx_event_touchpanel_t *) calloc(1, sizeof(nyx_event_touchpanel_t));

	if (NULL == event_ptr)
	{
		return event_ptr;
	}

	event_ptr->type = NYX_TOUCHPANEL_EVENT_TYPE_TOUCH;
	event_ptr->item_count = 0;
	return event_ptr;
}

nyx_error_t touchpanel_release_event(nyx_device_t *d, nyx_event_t *e)
{
	if (NULL == d)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	if (NULL == e)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	nyx_event_touchpanel_t *a = (nyx_event_touchpanel_t *) e;
	free(a);
	return NYX_ERROR_NONE;
}

static nyx_touchpanel_event_item_t *touch_event_get_next_item(
    nyx_event_touchpanel_t *i_event_ptr)
{
	nyx_touchpanel_event_item_t *item_ptr = NULL;
	assert(NULL != i_event_ptr);

	if (NULL == i_event_ptr)
	{
		return NULL;
	}

	if (i_event_ptr->item_count < NYX_MAX_TOUCH_EVENTS)
	{
		item_ptr = &i_event_ptr->item_array[i_event_ptr->item_count++];
	}
	else
	{
		nyx_error(MSGID_NYX_MOD_TP_TOOMANY_ITEMS_ERR, 0, "tried allocating too many touch items: event %p, item cnt %d, max %d",
		          i_event_ptr, i_event_ptr->item_count, NYX_MAX_TOUCH_EVENTS);
	}

	return item_ptr;
}

static nyx_touchpanel_event_item_t *touch_event_get_current_item(
    nyx_event_touchpanel_t *i_event_ptr)
{
	nyx_touchpanel_event_item_t *item_ptr = NULL;
	assert(NULL != i_event_ptr);

	if (NULL == i_event_ptr)
	{
		return NULL;
	}

	if (i_event_ptr->item_count > 0)
	{
		item_ptr = &i_event_ptr->item_array[i_event_ptr->item_count - 1];
	}
	else
	{
		nyx_error(MSGID_NYX_MOD_TP_NOTOUCH_ERR, 0, "No touch items available! event %p", i_event_ptr);
	}

	return item_ptr;
}

static inline int64_t get_ts_tval(struct timeval *tv)
{
	return tv->tv_sec * 1000000000LL + tv->tv_usec * 1000;
}

#define VBOXGUEST_DEVICE_NAME   "/dev/vboxguest"

/** Version of VMMDevRequestHeader structure. */
#define VMMDEV_REQUEST_HEADER_VERSION (0x10001)

#define VBOXGUEST_IOCTL_FLAG     0
#define VBOXGUEST_IOCTL_CODE_(Function, Size)  _IOC(_IOC_READ|_IOC_WRITE, 'V', (Function), (Size))
#define VBOXGUEST_IOCTL_CODE(Function, Size)   VBOXGUEST_IOCTL_CODE_((Function) | VBOXGUEST_IOCTL_FLAG, Size)
#define VBOXGUEST_IOCTL_VMMREQUEST(Size)       VBOXGUEST_IOCTL_CODE(3, (Size))

#pragma pack(4)
/** generic VMMDev request header */
typedef struct
{
	/** size of the structure in bytes (including body). Filled by caller */
	uint32_t size;
	/** version of the structure. Filled by caller */
	uint32_t version;
	/** type of the request */
	/*VMMDevRequestType*/ uint32_t requestType;
	/** return code. Filled by VMMDev */
	int32_t  rc;
	/** reserved fields */
	uint32_t reserved1;
	uint32_t reserved2;
} VMMdev_request_header;

/** mouse status request structure */
typedef struct
{
	/** header */
	VMMdev_request_header header;
	/** mouse feature mask */
	uint32_t mouseFeatures;
	/** mouse x position */
	int32_t pointerXPos;
	/** mouse y position */
	int32_t pointerYPos;
} VMMdev_req_mouse_status;

/**
 * mouse pointer shape/visibility change request
 */
typedef struct VMMdev_req_mouse_pointer
{
	/** Header. */
	VMMdev_request_header header;
	/** VBOX_MOUSE_POINTER_* bit flags. */
	uint32_t fFlags;
	/** x coordinate of hot spot. */
	uint32_t xHot;
	/** y coordinate of hot spot. */
	uint32_t yHot;
	/** Width of the pointer in pixels. */
	uint32_t width;
	/** Height of the pointer in scanlines. */
	uint32_t height;
	/** Pointer data. */
	char pointerData[4];
} VMMdev_req_mouse_pointer;

/* The purpose of this function is to enable mouse pointer on the screen
   for virtualbox qemux86 images, by firing appropriate ioctls to vbox driver */
static void init_vbox_touchpanel(void)
{
	// Open the VirtualBox kernel module driver
	int vbox_fd = open(VBOXGUEST_DEVICE_NAME, O_RDWR, 0);

	if (vbox_fd < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_VBOX_OPEN_ERR, 0, "ERROR: vboxguest module open failed: %d", errno);
		goto error;
	}

	VMMdev_req_mouse_status Req;
	Req.header.size        = (uint32_t)sizeof(VMMdev_req_mouse_status);
	Req.header.version     = 0x10001;   // VMMDEV_REQUEST_HEADER_VERSION;
	Req.header.requestType = 2;         // VMMDevReq_SetMouseStatus;
	Req.header.rc          = -1;        // VERR_GENERAL_FAILURE;
	Req.header.reserved1   = 0;
	Req.header.reserved2   = 0;

	// set MouseGuestNeedsHostCursor (bit 2)
	Req.mouseFeatures = (1 << 2);
	Req.pointerXPos = 0;
	Req.pointerYPos = 0;

	// perform VMM request
	if (ioctl(vbox_fd, VBOXGUEST_IOCTL_VMMREQUEST(Req.header.size),
	          (void *)&Req.header) < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_IOCTL_ERR, 0, "ERROR: vboxguest rms ioctl failed: %d", errno);
		goto error;
	}
	else if (Req.header.rc < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_IOCTL_READ_ERR, 0, "ERROR: vboxguest SetMouseStatus failed: %d", Req.header.rc);
		goto error;
	}

	VMMdev_req_mouse_pointer mpReq;
	mpReq.header.size        = (uint32_t)sizeof(VMMdev_req_mouse_pointer);
	mpReq.header.version     = 0x10001; // VMMDEV_REQUEST_HEADER_VERSION;
	mpReq.header.requestType = 3;       // VMMDevReq_SetPointerShape;
	mpReq.header.rc          = -1;      // VERR_GENERAL_FAILURE;
	mpReq.header.reserved1   = 0;
	mpReq.header.reserved2   = 0;

	// set fields for SetPointerShape (most importantly VISIBLE)
	mpReq.fFlags = 1;           // VBOX_MOUSE_POINTER_VISIBLE;
	mpReq.xHot = 0;
	mpReq.yHot = 0;
	mpReq.width = 0;
	mpReq.height = 0;
	mpReq.pointerData[0] = 0;
	mpReq.pointerData[1] = 0;
	mpReq.pointerData[2] = 0;
	mpReq.pointerData[3] = 0;

	// perform VMM request
	if (ioctl(vbox_fd, VBOXGUEST_IOCTL_VMMREQUEST(mpReq.header.size),
	          (void *)&mpReq.header) < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_IOCTL_REQUEST_ERR, 0,"ERROR: vboxguest mpr ioctl failed: %d", errno);
		goto error;
	}
	else if (mpReq.header.rc < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_SETPTR_ERR, 0,"ERROR: vboxguest SetPointerShape failed: %d", mpReq.header.rc);
		goto error;
	}

	return;
error:

	if (vbox_fd >= 0)
	{
		close(vbox_fd);
	}

	return;
}


/*
 * FIXME: The following two definitions are a temporary hack to work around
 * the fact that the XML file parsing reads in all the cypress-library
 * settings that we don't need or want (for dependency reasons)
 */
static general_settings_t sGeneralSettings =
{
	.coordBufSize = 6,
	.fingerDownThreshold = 0
};

/*
 * "/dev/fb" is a Palm-era name. Mainline fbdev creates /dev/fb0, and a
 * DRM-only board creates neither, so try the conventional node first and
 * keep the old one as a fallback.
 */
static const char *const framebuf_devices[] = { "/dev/fb0", "/dev/fb" };

static int
get_display_res(int *x, int *y)
{
	struct fb_var_screeninfo varinfo;
	unsigned int n;

	for (n = 0; n < G_N_ELEMENTS(framebuf_devices); n++)
	{
		int displayFd = open(framebuf_devices[n], O_RDONLY);

		if (displayFd < 0)
		{
			continue;
		}

		if (ioctl(displayFd, FBIOGET_VSCREENINFO, &varinfo) < 0)
		{
			nyx_error(MSGID_NYX_MOD_TP_VSCREEN_INFO_ERR, 0,
			          "Error in getting var screen info from %s",
			          framebuf_devices[n]);
			close(displayFd);
			continue;
		}

		close(displayFd);

		*x = varinfo.xres;
		*y = varinfo.yres;

		return 0;
	}

	return -1;
}


#define TP_BITS_PER_LONG   (sizeof(unsigned long) * 8)
#define TP_NLONGS(x)       (((x) + TP_BITS_PER_LONG - 1) / TP_BITS_PER_LONG)
#define TP_TEST_BIT(bit, array) \
	(((array)[(bit) / TP_BITS_PER_LONG] >> ((bit) % TP_BITS_PER_LONG)) & 1)

/*
 * Whether this panel reports multitouch, which decides how its events are read
 * below.
 *
 * This used to be a build-time decision: two copies of this module, touchpanel
 * and touchpanel_mtdev, picked per machine in nyx-modules-machines.inc. The
 * mtdev copy could not simply replace the other, because mtdev_new_open()
 * succeeds on any evdev node - including one that only has ABS_X/ABS_Y - so its
 * own "no mtdev" fallback never triggered on a single-touch panel. It took the
 * slot path instead, where handle_new_mt_event() looks at nothing but ABS_MT_*,
 * and dropped every event the panel sent.
 *
 * So ask the device what the two flags used to assert. A panel that has
 * ABS_MT_POSITION_X is read through mtdev, which also normalises protocol A
 * into slots; anything else goes through the single-touch path.
 */
static bool
touchpanel_has_multitouch(int fd)
{
	unsigned long absbits[TP_NLONGS(ABS_CNT)];

	memset(absbits, 0, sizeof(absbits));

	if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0)
	{
		nyx_warn(MSGID_NYX_MOD_TP_MT_PROBE_ERR, 0,
		         "Cannot read the ABS capabilities of the touchpanel (%s), "
		         "assuming single touch", strerror(errno));
		return false;
	}

	return TP_TEST_BIT(ABS_MT_POSITION_X, absbits);
}


static float scaleX = 1.0f, scaleY = 1.0f;

/* Where the event readers below are in the touchscreen's stream. */
static int currentSlot = 0;
static int touchButtonState = 0;

/* Let go of the touchscreen and of everything read from it so far. */
static void
close_touchpanel(void)
{
	tp_source_close(&touchpanel_source);
	deinit_gesture_state_machine();

	if (ts_mtdev)
	{
		mtdev_close_delete(ts_mtdev);
		ts_mtdev = NULL;
	}

	free(mt_slots);
	mt_slots = NULL;

	currentSlot = 0;
	touchButtonState = 0;
	touchpanel_event_list.input_filled = 0;
	touchpanel_event_list.input_read = 0;
}

/* Open the touchscreen, if there is one now. */
static int
open_touchpanel(void)
{
	static bool vbox_done = false;
	struct input_absinfo abs;
	int  maxX = 0, maxY = 0, sXres = 0, sYres = 0, ret = -1;

	if (!tp_source_open(&touchpanel_source))
	{
		return -1;
	}

	ret = ioctl(touchpanel_source.fd, EVIOCGABS(0), &abs);

	if (ret < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_EVENT_HLIMIT_ERR, 0,"Error in fetching screen horizontal limits");
		goto error;
	}

	maxX = abs.maximum;

	ret = ioctl(touchpanel_source.fd, EVIOCGABS(1), &abs);

	if (ret < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_EVENT_VLIMIT_ERR, 0, "Error in fetching screen vertical limits");
		goto error;
	}

	maxY = abs.maximum;

	// The following function is valid only for virtualbox qemux86 image
	if (!vbox_done)
	{
		init_vbox_touchpanel();
		vbox_done = true;
	}

	init_gesture_state_machine(&sGeneralSettings, 1);

	/*
	 * The display resolution is only used to scale the reported coordinates
	 * into panel pixels, so not having it is not a reason to refuse to open.
	 * It used to be one: a failure here returned NYX_ERROR_GENERIC out of
	 * nyx_module_open, and on every machine that has no framebuffer node -
	 * which since the move to DRM is all of them - that left
	 * luna-displaymanager with no touchpanel handle at all. Touching the
	 * screen then never refreshed its inactivity timer, so the display
	 * dimmed, blanked and let the device suspend under the user's finger.
	 *
	 * Fall back to the touchscreen's own coordinate space. The one consumer
	 * of these events cares that a finger is down, not where it is.
	 */
	if (maxX > 0 && maxY > 0 && get_display_res(&sXres, &sYres) == 0)
	{
		scaleX = (float)sXres / (float)maxX;
		scaleY = (float)sYres / (float)maxY;
	}
	else
	{
		nyx_info(MSGID_NYX_MOD_TP_RES_ERR, 0,
		         "No display resolution available, reporting touch coordinates unscaled");
		scaleX = 1.0f;
		scaleY = 1.0f;
	}

	/* initialize the mtdev instance for this touchscreen */
	if (touchpanel_has_multitouch(touchpanel_source.fd))
	{
		ts_mtdev = mtdev_new_open(touchpanel_source.fd);

		if (!ts_mtdev)
		{
			nyx_warn(MSGID_NYX_MOD_TP_MTDEV_OPEN_ERR, 0,
			         "Panel reports multitouch but mtdev would not open it, "
			         "falling back to single touch");
		}
	}
	else
	{
		nyx_info(MSGID_NYX_MOD_TP_SINGLE_TOUCH, 0,
		         "Touchpanel reports no multitouch axes, reading it as single touch");
	}

	if (ts_mtdev)
	{
		int iSlot = 0;

		nyx_debug("[touchpanel] mtdev initialized.");
		mt_slots = (mt_slot_t *)calloc(MAX_MT_SLOTS, sizeof(mt_slot_t));

		if (mt_slots == NULL)
		{
			ret = -1;
			goto error;
		}

		for (; iSlot < MAX_MT_SLOTS; iSlot++)
		{
			mt_slots[iSlot].tracking_id = -1;
			mt_slots[iSlot].previous_tracking_id = -1;
			mt_slots[iSlot].nyx_finger = NULL;
		}
	}

	return 0;
error:
	close_touchpanel();
	return ret;
}

static int
init_touchpanel(void)
{
	/*
	 * luneos-device-config derives the touchscreen node - exactly one input
	 * device advertises ID_INPUT_TOUCHSCREEN, so it needs no per-device
	 * knowledge - and writes it here. Fall back to the compile-time define
	 * for the machines still built that way, then to the udev symlink.
	 */
	gchar *path = nyx_conf_get_path("module.touchpanel", "path");

	if (!path)
	{
#ifdef TOUCHPANEL_DEVICE
		path = g_strdup(TOUCHPANEL_DEVICE);
#else
		path = g_strdup("/dev/input/touchscreen0");
#endif
	}

	if (!tp_source_init(&touchpanel_source, path,
	                    nyx_conf_get_path("module.touchpanel", "name")))
	{
		return -1;
	}

	if (open_touchpanel() == 0)
	{
		return 0;
	}

	/*
	 * No touchscreen yet is not a failure: it may only be registered once the
	 * compositor has powered the panel. The caller opens this module once and
	 * would otherwise go without touch events until it is restarted, dimming
	 * and blanking the display under the user's finger.
	 */
	if (tp_source_can_wait(&touchpanel_source))
	{
		nyx_warn(MSGID_NYX_MOD_TP_OPEN_ERR, 0,
		         "No touchpanel at %s or named \"%s\" yet, waiting for it",
		         touchpanel_source.path,
		         touchpanel_source.name ? touchpanel_source.name : "");
		return 0;
	}

	nyx_error(MSGID_NYX_MOD_TP_OPEN_ERR, 0,"Error in opening touchpanel event device");
	tp_source_free(&touchpanel_source);
	return -1;
}


nyx_error_t nyx_module_open(nyx_instance_t i, nyx_device_t **d)
{

	touchpanel_device_t *touchpanel_device = (touchpanel_device_t *) calloc(
	            1, sizeof(touchpanel_device_t));

	if (G_UNLIKELY(!touchpanel_device))
	{
		nyx_error(MSGID_NYX_MOD_TP_OUT_OF_MEMORY, 0, "Out of memory");
		return NYX_ERROR_OUT_OF_MEMORY;
	}


	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                                     NYX_GET_EVENT_SOURCE_MODULE_METHOD, "touchpanel_get_event_source");

	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_GET_EVENT_MODULE_METHOD, "touchpanel_get_event");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_RELEASE_EVENT_MODULE_METHOD, "touchpanel_release_event");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_SET_OPERATING_MODE_MODULE_METHOD, "touchpanel_set_operating_mode");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_TOUCHPANEL_SET_ACTIVE_SCAN_RATE_MODULE_METHOD,
	                           "touchpanel_set_active_scan_rate");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_TOUCHPANEL_SET_IDLE_SCAN_RATE_MODULE_METHOD,
	                           "touchpanel_set_idle_scan_rate");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_TOUCHPANEL_GET_IDLE_SCAN_RATE_MODULE_METHOD,
	                           "touchpanel_get_idle_scan_rate");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_TOUCHPANEL_GET_ACTIVE_SCAN_RATE_MODULE_METHOD,
	                           "touchpanel_get_active_scan_rate");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_TOUCHPANEL_SET_MODE_MODULE_METHOD, "touchpanel_set_mode");
	nyx_module_register_method(i, (nyx_device_t *) touchpanel_device,
	                           NYX_TOUCHPANEL_GET_MODE_MODULE_METHOD, "touchpanel_get_mode");

	*d = (nyx_device_t *) touchpanel_device;

	if (init_touchpanel() < 0)
	{
		goto fail_unlock_settings;
	}

	/* Not armed here: whoever wants the gesture asks for it with set_mode. */
	tp_wake_load(&touchpanel_wake);

	return NYX_ERROR_NONE;

fail_unlock_settings:
	return NYX_ERROR_GENERIC;
}

nyx_error_t nyx_module_close(nyx_device_t *d)
{

	touchpanel_device_t *touchpanel_device = (touchpanel_device_t *) d;

	if (touchpanel_device->current_event_ptr)
	{
		touchpanel_release_event(d,
		                         (nyx_event_t *) touchpanel_device->current_event_ptr);
	}

	nyx_debug("Freeing touchpanel %p", d);

	close_touchpanel();
	tp_source_free(&touchpanel_source);
	free(d);
	tp_wake_free(&touchpanel_wake);

	return NYX_ERROR_NONE;
}

nyx_error_t touchpanel_get_event_source(nyx_device_t *d, int *f)
{

	if (NULL == d)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	if (NULL == f)
	{
		return NYX_ERROR_INVALID_VALUE;
	}

	/* Not the touchscreen itself, which may not be there yet. */
	*f = touchpanel_source.poll_fd;

	return NYX_ERROR_NONE;
}

nyx_error_t touchpanel_set_operating_mode(nyx_device_t *d,
        nyx_operating_mode_t m)
{
	return NYX_ERROR_NOT_IMPLEMENTED;
}

void
get_time_stamp(time_stamp_t *pTime)
{
	struct timeval tv;
	(void)gettimeofday(&tv, NULL);

	pTime->time.tv_sec = tv.tv_sec;
	pTime->time.tv_nsec = tv.tv_usec * 1000;
}


int cachedX, cachedY;

static void
generate_mouse_gesture(int touchButtonState)
{
	int32_t xOrd[2], yOrd[2], wOrd[2], fingers;
	time_stamp_t eventTime;
	int num_events = 0;

	get_time_stamp(&eventTime);
	xOrd[0] = cachedX;
	yOrd[0] = cachedY;
	wOrd[0] = touchButtonState ? 1 : 0;
	fingers = touchButtonState ? 1 : 0;

	xOrd[1] = 0;
	yOrd[1] = 0;
	wOrd[1] = 0;

	/* track this new coordinate */
	gesture_state_machine(xOrd, yOrd, wOrd, fingers, &eventTime,
	                      touchpanel_event_list.input, &num_events);
	/* process the modifications */
	touchpanel_event_list.input_filled = num_events * sizeof(input_event_t);
	touchpanel_event_list.input_read = 0;
}


/**
 * An EV_SYN event that is a flag to indicate that we've just started a plugin
 * and anything expecting us to be in a certain state should clear its state
 */
#define SYN_START       8

static void handle_new_mt_event(input_event_t *event)
{
	/* safety check */
	if ((NULL == ts_mtdev) || (NULL == mt_slots))
		return;

	nyx_debug("[touchpanel] ABS=%x KEY=%x,SYN=%x", EV_ABS, EV_KEY, EV_SYN);
	nyx_debug("[touchpanel] event->type = %x, event->code = %x, event->value=%d", event->type, event->code, (int) (event->value));

	/* if the current slot has changed, it should be the first thing we get */
	if ((event->type == EV_ABS) && (event->code == ABS_MT_SLOT))
		currentSlot = (int) (event->value);

	/* if the current slot is not valid, then skip the event */
	if (currentSlot < 0 || currentSlot >= MAX_MT_SLOTS)
		return;

	if ((event->type == EV_ABS) && (event->code == ABS_MT_TRACKING_ID))
		mt_slots[currentSlot].tracking_id = (int) (event->value);

    else if ((event->type == EV_ABS) && (event->code == ABS_MT_POSITION_X))
            mt_slots[currentSlot].posX =  (int) (event->value * scaleX);

    else if ((event->type == EV_ABS) && (event->code == ABS_MT_POSITION_Y))
            mt_slots[currentSlot].posY = (int) (event->value * scaleY);

	else if (event->type == EV_SYN && event->code == SYN_REPORT)
    {
        int num_events=0;
        time_stamp_t eventTime;
        get_time_stamp(&eventTime);

		/* Now process all the changes */
		int iSlot = 0;
        for( ; iSlot < MAX_MT_SLOTS; iSlot++ )
        {
            if((mt_slots[iSlot].tracking_id != -1) && (mt_slots[iSlot].previous_tracking_id == -1))
			{
				/* a new finger has appeared */
				nyx_debug("[touchpanel] new finger");
				mt_slots[iSlot].nyx_finger = add_new_finger(mt_slots[iSlot].posX, mt_slots[iSlot].posY, 1, &eventTime);
				mt_slots[iSlot].previous_tracking_id = mt_slots[iSlot].tracking_id;
			}
			else if((mt_slots[iSlot].tracking_id == -1) && (mt_slots[iSlot].previous_tracking_id != -1))
			{
				/* a finger has been released */
				nyx_debug("[touchpanel] release finger");
				update_finger(mt_slots[iSlot].nyx_finger, mt_slots[iSlot].posX, mt_slots[iSlot].posY, 0, &eventTime);

				mt_slots[iSlot].nyx_finger = NULL;
				mt_slots[iSlot].previous_tracking_id = mt_slots[iSlot].tracking_id;
			}
			else if(mt_slots[iSlot].tracking_id != -1)
			{
				nyx_debug("[touchpanel] update finger");
				/* simple move gesture */
				update_finger(mt_slots[iSlot].nyx_finger, mt_slots[iSlot].posX, mt_slots[iSlot].posY, 1, &eventTime);
			}
        }

		gesture_state_machine_process(&eventTime, touchpanel_event_list.input+touchpanel_event_list.input_filled/sizeof(input_event_t), &num_events);
	    touchpanel_event_list.input_filled+=num_events * sizeof(input_event_t);
    }
}

static void handle_new_event(input_event_t *event)
{
	// Truncate scaled X & Y coordinate values
	if ((event->type == EV_ABS) && (event->code == ABS_X))
	{
		cachedX = (int)(event->value * scaleX);
	}

	else if ((event->type == EV_ABS) && (event->code == ABS_Y))
	{
		cachedY = (int)(event->value * scaleY);
	}

	// qemu touchpanel sends BTN_TOUCH, virtualbox touchpanel sends BTN_LEFT
	else if ((event->type == EV_KEY) && ((event->code == BTN_TOUCH) ||
	                                     (event->code == BTN_LEFT)))
	{
		// save touchButtonState (up or down)
		touchButtonState = event->value;

		if (touchButtonState == 0)
		{
			/* generate another event with the coordinates and time of the
			* release point so that we can calculate how long the mouse
			* button has been down in the same spot and not create flicks
			* if it has been down for long enough
			*/
			generate_mouse_gesture(1);
		}
	}
	else if (event->type == EV_SYN)
	{
		generate_mouse_gesture(touchButtonState);
	}

	if ((event->type == EV_REL && event->code == REL_WHEEL) ||
	        (event->type == EV_KEY && (event->code == BTN_MIDDLE ||
	                                   event->code == BTN_SIDE ||
	                                   event->code == BTN_EXTRA || event->code == BTN_FORWARD ||
	                                   event->code == BTN_BACK || event->code == BTN_TASK)))
	{
		memcpy(&touchpanel_event_list.input[0], event, sizeof(input_event_t));
		// Forward an EV_SYN after the key event, to make sure it is processed immediately.
		input_event_t syn_event;
		syn_event.time = event->time;
		syn_event.type = EV_SYN;
		syn_event.code = SYN_START;
		syn_event.value = 0;

		memcpy(&touchpanel_event_list.input[1], &syn_event, sizeof(input_event_t));

		touchpanel_event_list.input_filled = 2 * sizeof(input_event_t);
		touchpanel_event_list.input_read = 0;
	}

	return;
}

static struct pollfd fds[1];

static int
read_input_event(void)
{
	int numEvents = 0;
	int rd = 0;
	input_event_t pEvent;
	bool changed = tp_source_changed(&touchpanel_source);

	/* An unregistered device stays readable for ever, with nothing to read. */
	if (tp_source_is_gone(&touchpanel_source))
	{
		nyx_warn(MSGID_NYX_MOD_TP_GONE, 0,
		         "The touchpanel is gone, waiting for it to come back");
		close_touchpanel();
		changed = true;
	}

	if (touchpanel_source.fd < 0)
	{
		if (!changed || open_touchpanel() < 0)
		{
			return 0;
		}

		nyx_info(MSGID_NYX_MOD_TP_APPEARED, 0, "The touchpanel appeared");
	}

	fds[0].fd = touchpanel_source.fd;
	fds[0].events = POLLIN;

	/* A multitouch panel is read through mtdev, which turns protocol A into the
	   slots handle_new_mt_event() expects. */
	if (ts_mtdev)
	{
		touchpanel_event_list.input_filled = 0;
		touchpanel_event_list.input_read = 0;

		if (!mtdev_idle(ts_mtdev, touchpanel_source.fd, 0))
		{
			while (mtdev_get(ts_mtdev, touchpanel_source.fd, (struct input_event *)&pEvent, 1) > 0)
			{
				numEvents++;

				if (tp_wake_is_gesture(&touchpanel_wake, pEvent.type, pEvent.code, pEvent.value))
				{
					size_t at = touchpanel_event_list.input_filled / sizeof(input_event_t);

					touchpanel_event_list.input_filled =
					    queue_wake_gesture(&pEvent, at) * sizeof(input_event_t);
					continue;
				}

				handle_new_mt_event(&pEvent);
			}
		}
	}
	else
	{
		/* Everything else is read as single touch: ABS_X/ABS_Y and BTN_TOUCH. */
		int ret_val = poll(fds, 1, 0);

		if (ret_val <= 0)
		{
			return 0;
		}

		if (fds[0].revents & POLLIN)
		{
			rd = read(fds[0].fd, &pEvent, sizeof(input_event_t));

			if (rd < 0 && errno != EINTR)
			{
				nyx_error(MSGID_NYX_MOD_TP_EVT_READ_ERR, 0, "Failed to read events from keypad event file");
				return -1;
			}

			if (rd == (int) sizeof(input_event_t) &&
			        tp_wake_is_gesture(&touchpanel_wake, pEvent.type, pEvent.code, pEvent.value))
			{
				touchpanel_event_list.input_filled =
				    queue_wake_gesture(&pEvent, 0) * sizeof(input_event_t);
				touchpanel_event_list.input_read = 0;
				return 1;
			}

			handle_new_event(&pEvent);
		}
	}

	return numEvents;
}

nyx_error_t touchpanel_get_event(nyx_device_t *d, nyx_event_t **e)
{
	int event_count = 0;
	int event_iter = 0;
	static int read_input = 0;

	nyx_event_t *p_generated = NULL;
	touchpanel_device_t *touch_device = (touchpanel_device_t *) d;

	/*
	 * Event bookkeeping...
	 */
	if (!read_input)
	{
		read_input_event();
		/* Still ours: one that was handed out is no longer pointed to. */
		free(touch_device->current_event_ptr);
		touch_device->current_event_ptr = NULL;
		read_input = 1;
	}

	/*
	* Event bookkeeping...
	*/
	event_count = touchpanel_event_list.input_filled / sizeof(input_event_t);
	event_iter = touchpanel_event_list.input_read / sizeof(input_event_t);

	if (event_iter == event_count)
	{
		read_input = 0;
	}

	if (touch_device->current_event_ptr == NULL)
	{
		/*
		* let's allocate new event and hold it here.
		*/
		touch_device->current_event_ptr = touch_event_create();

		if (touch_device->current_event_ptr == NULL)
		{
			return NYX_ERROR_OUT_OF_MEMORY;
		}
	}

	touch_device->current_event_ptr->_parent.type = NYX_EVENT_TOUCHPANEL;

	for (; event_iter < event_count; event_iter++)
	{
		input_event_t *input_event_ptr;
		nyx_touchpanel_event_item_t *item_ptr;
		input_event_ptr = &touchpanel_event_list.input[event_iter];

		touchpanel_event_list.input_read += sizeof(input_event_t);

		switch (input_event_ptr->type)
		{
			case EV_FINGERID:
				item_ptr = touch_event_get_next_item(
				               touch_device->current_event_ptr);

				if (NULL == item_ptr)
				{
					p_generated = (nyx_event_t *) touch_device->current_event_ptr;
					touch_device->current_event_ptr = touch_event_create();
					item_ptr = touch_event_get_next_item(
					               touch_device->current_event_ptr);
				}

				if (NULL != item_ptr)
				{
					touch_item_reset(item_ptr);
					item_ptr->finger = input_event_ptr->value * 1000
					                   + input_event_ptr->code;
					item_ptr->timestamp = get_ts_tval(&(input_event_ptr->time));
				}

				break;

			case EV_ABS:
				item_ptr = touch_event_get_current_item(
				               touch_device->current_event_ptr);

				if (NULL != item_ptr)
				{
					if (ABS_X == input_event_ptr->code)
					{
						item_ptr->x = input_event_ptr->value;
					}
					else if (ABS_Y == input_event_ptr->code)
					{
						item_ptr->y = input_event_ptr->value;
					}
					else
					{
						nyx_error(MSGID_NYX_MOD_TP_ABS_ERR, 0, "Unexpected code 0x%x", input_event_ptr->code);
					}
				}

				break;

			case EV_KEY:
				item_ptr = touch_event_get_current_item(
				               touch_device->current_event_ptr);

				if (NULL != item_ptr)
				{
					if (BTN_TOUCH == input_event_ptr->code)
					{
						if (1 == input_event_ptr->value)
						{
							item_ptr->state = NYX_TOUCHPANEL_STATE_DOWN;
						}
						else
						{
							item_ptr->state = NYX_TOUCHPANEL_STATE_UP;
						}
					}
					else if (KEY_WAKEUP == input_event_ptr->code)
					{
						/* Only queue_wake_gesture() puts this key in the
						 * list. */
						item_ptr->gestureKey = KEY_WAKEUP;
					}
				}

				break;

			case EV_SYN:
				p_generated = (nyx_event_t *) touch_device->current_event_ptr;
				touch_device->current_event_ptr = NULL;

				break;

			default:
				nyx_warn(MSGID_NYX_MOD_TP_INVALID_EVENT, 0, "Invalid event type (0x%x)", input_event_ptr->type);
				break;
		}

		// Generated event, bail out and let the caller know.
		if (NULL != p_generated)
		{
			break;
		}
	}

	*e = p_generated;

	return NYX_ERROR_NONE;
}

nyx_error_t touchpanel_set_active_scan_rate(nyx_device_t *d, unsigned int r)
{
	return NYX_ERROR_NOT_IMPLEMENTED;
}

nyx_error_t touchpanel_set_idle_scan_rate(nyx_device_t *d, unsigned int r)
{
	return NYX_ERROR_NOT_IMPLEMENTED;
}

nyx_error_t touchpanel_get_active_scan_rate(nyx_device_t *d, unsigned int *r)
{
	return NYX_ERROR_NOT_IMPLEMENTED;
}

nyx_error_t touchpanel_get_idle_scan_rate(nyx_device_t *d, unsigned int *r)
{
	return NYX_ERROR_NOT_IMPLEMENTED;
}

/*
 * The one mode this module acts on is NYX_TOUCHPANEL_MODE_WAKE_GESTURE, on a
 * device whose nyx.conf names the driver's switch for it. Everywhere else the
 * answer is what it always was, NYX_ERROR_NOT_IMPLEMENTED, which is also how a
 * caller learns that the device has no wake gesture.
 */
nyx_error_t touchpanel_set_mode(nyx_device_t *d, int m)
{
	touchpanel_device_t *touchpanel_device = (touchpanel_device_t *) d;
	nyx_error_t error;

	if (NULL == d)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	error = tp_wake_arm(&touchpanel_wake,
	                    (m & NYX_TOUCHPANEL_MODE_WAKE_GESTURE) != 0);

	if (NYX_ERROR_NONE == error)
	{
		touchpanel_device->mode = m;
	}

	return error;
}

nyx_error_t touchpanel_get_mode(nyx_device_t *d, int *m)
{
	touchpanel_device_t *touchpanel_device = (touchpanel_device_t *) d;

	if (NULL == d)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	if (NULL == m)
	{
		return NYX_ERROR_INVALID_VALUE;
	}

	if (!tp_wake_supported(&touchpanel_wake))
	{
		return NYX_ERROR_NOT_IMPLEMENTED;
	}

	*m = touchpanel_device->mode;
	return NYX_ERROR_NONE;
}
