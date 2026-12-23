/*
 * BOOX Note Air 4C fingerprint sensor (MicroArray, match-on-TrustZone)
 *
 * The sensor sits on a TrustZone-owned SPI bus. Capture, enrolment and
 * matching run in the signed QSEE app "mafp"; the kernel module air4c_qsee
 * exposes it as /dev/air4c-qsee. The app keeps its templates through the
 * QSEE file listener (ID 10), which this driver serves from STORE_DIR.
 * The protocol was worked out by tracing the Android driver, which is
 * closed source.
 *
 * TA calls block for up to a few seconds, so every action runs on a worker
 * thread (GTask); progress is reported on the device's main context.
 *
 * System suspend: a running enroll, verify or identify is
 * parked, not cancelled. suspend asks the worker to stop at its next finger
 * wait, between TA calls (the touch wait is kicked so it returns at once),
 * and completes once it is parked; resume lets it continue the same action.
 * An action that ends before it parks completes the suspend as it ends.
 * Without this, libfprint cancelled the action, and fprintd's close then
 * failed while the worker was still in a TA call, leaving the reader stuck.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#define FP_COMPONENT "air4cmoc"

#include "drivers_api.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STORE_DIR       "/var/lib/air4c-fp"
#define SEND_CAP        0x20000
#define LISTENER_ID     10
#define LISTENER_SIZE   20480
#define FS_CHUNK        20000
#define FS_PATH_MAX     256
#define FS_MAX_FDS      8
#define ENROLL_TIMES    14
#define POLL_US         50000
#define VERIFY_ATTEMPTS 3

/* Must match drivers/firmware/qcom/air4c_qsee.c */
struct air4c_qsee_load
{
  char     name[32];
  uint32_t app_id;
};

struct air4c_qsee_listener
{
  uint32_t id;
  uint32_t size;
};

struct air4c_qsee_call
{
  uint64_t buf;
  uint32_t len;
  uint32_t cap;
  uint64_t lbuf;
  uint32_t lcap;
  uint32_t llen;
  uint32_t lstatus;
  uint32_t state;
  uint32_t lid;
  uint32_t result;
};

#define AIR4C_QSEE_LOAD   _IOWR (0xA4, 1, struct air4c_qsee_load)
#define AIR4C_QSEE_LISTEN _IOW (0xA4, 2, struct air4c_qsee_listener)
#define AIR4C_QSEE_SEND   _IOWR (0xA4, 3, struct air4c_qsee_call)
#define AIR4C_QSEE_RESUME _IOWR (0xA4, 4, struct air4c_qsee_call)

struct air4c_qsee_wait
{
  guint32 timeout_ms;
  guint32 count;
};

#define AIR4C_QSEE_IRQ_ARM  _IO (0xA4, 5)
#define AIR4C_QSEE_IRQ_WAIT _IOWR (0xA4, 6, struct air4c_qsee_wait)
#define AIR4C_QSEE_IRQ_KICK _IO (0xA4, 7)
#define IRQ_WAIT_MS         2000  /* the stock HAL refreshes db + f6 every 2 s */

/* mafp commands */
enum {
  CMD_INIT = 0xc8, CMD_SERVICE_INIT = 0xc9, CMD_SET_GROUP = 0xca,
  CMD_PRE_ENROLL = 0xcd, CMD_ENROLL_START = 0xce, CMD_DO_ENROLL = 0xcf,
  CMD_ENROLL_FINISH = 0xd0, CMD_CANCEL = 0xd1, CMD_DETECT = 0xd2,
  CMD_DETECT_ENERGY = 0xd3, CMD_GET_ENERGY = 0xd4, CMD_VERIFY = 0xd5,
  CMD_UPDATE_AUTH = 0xd6, CMD_REMOVE = 0xd7, CMD_CALC_IRQ = 0xda,
  CMD_DB = 0xdb, CMD_SAVE_PARAS = 0xdd, CMD_ENUMERATE = 0xe2, CMD_E4 = 0xe4,
  CMD_CHIPID = 0xef, CMD_REFRESH_CALILINE = 0xf6, CMD_AUTH_ID = 0xfb,
};

enum {
  SZ_INIT = 1032, SZ_SERVICE = 384, SZ_GROUP = 340, SZ_DETECT = 15368,
  SZ_DETECT_ENERGY = 15372, SZ_DO_ENROLL = 92168, SZ_VERIFY = 92248,
};

#define CHIP_ID          0x24
#define VERIFY_BAD_IMAGE 0xfffff38fu

/* file listener operations */
enum {
  FS_OPEN = 0x202, FS_READ = 0x207, FS_WRITE = 0x208, FS_CLOSE = 0x209,
  FS_ERRNO = 0x21c,
};

struct _FpiDeviceAir4cmoc
{
  FpDevice      parent;

  int           fd;
  guint8       *abuf;
  guint8       *lbuf;
  guint8        config[60];
  int           fs_fds[FS_MAX_FDS];
  int           fs_errno;
  GMainContext *ctx;

  /* The app stays loaded for the life of this object (fprintd runs with
   * --no-timeout); open and close only claim it. One worker at a time. */
  GMutex        lock;
  gboolean      started;
  gboolean      broken;     /* an ioctl failed: restart on the next open */
  gboolean      irq_ok;     /* the kernel has the touch interrupt */
  gboolean      need_lift;  /* a finger may still rest from the last action */

  /* System suspend: pm_suspend (pm_lock) parks the worker at a wait;
   * pm_pending (main context) means fpi_device_suspend_complete is owed. */
  GMutex        pm_lock;
  GCond         pm_cond;
  gboolean      pm_suspend;
  gboolean      pm_pending;
};

G_DECLARE_FINAL_TYPE (FpiDeviceAir4cmoc, fpi_device_air4cmoc, FPI, DEVICE_AIR4CMOC, FpDevice)
G_DEFINE_TYPE (FpiDeviceAir4cmoc, fpi_device_air4cmoc, FP_TYPE_DEVICE)

static inline guint32
rd32 (const guint8 *b, int word)
{
  guint32 v;

  memcpy (&v, b + 4 * word, 4);
  return GUINT32_FROM_LE (v);
}

static inline void
wr32 (guint8 *b, gsize off, guint32 v)
{
  v = GUINT32_TO_LE (v);
  memcpy (b + off, &v, 4);
}

/* ---- file listener ------------------------------------------------- */

static gboolean
fs_path_ok (const char *path)
{
  gsize n = strlen (STORE_DIR);

  return strncmp (path, STORE_DIR "/", n + 1) == 0 &&
         strstr (path, "/../") == NULL && strchr (path + n + 1, '/') == NULL &&
         path[n + 1] != '\0' && strcmp (path + n + 1, "..") != 0;
}

static gboolean
fs_fd_known (FpiDeviceAir4cmoc *self, int fd)
{
  for (int i = 0; i < FS_MAX_FDS; i++)
    if (self->fs_fds[i] == fd && fd >= 0)
      return TRUE;
  return FALSE;
}

static void
fs_answer (guint8 *b, guint32 word0, gint32 ret)
{
  memset (b, 0, LISTENER_SIZE);
  wr32 (b, 0, word0);
  wr32 (b, 4, (guint32) ret);
}

static void
fs_handle (FpiDeviceAir4cmoc *self, guint8 *b)
{
  guint32 op = rd32 (b, 0);

  switch (op)
    {
    case FS_OPEN: {
        char path[FS_PATH_MAX + 1];
        gint32 flags;
        int fd = -1, slot = -1;
        const int ok = O_RDONLY | O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND;

        memcpy (path, b + 4, FS_PATH_MAX);
        path[FS_PATH_MAX] = '\0';
        flags = (gint32) rd32 (b + 4 + FS_PATH_MAX, 0);
        for (int i = 0; i < FS_MAX_FDS; i++)
          if (self->fs_fds[i] < 0)
            {
              slot = i;
              break;
            }
        if (!fs_path_ok (path))
          self->fs_errno = ENOENT;
        else if (flags & ~ok)
          self->fs_errno = EINVAL;
        else if (slot < 0)
          self->fs_errno = EMFILE;
        else if ((fd = open (path, flags | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
          self->fs_errno = errno;
        else
          self->fs_fds[slot] = fd;
        fp_dbg ("fs open %s flags %#x -> %d", path, flags, fd);
        fs_answer (b, FS_OPEN, fd);
        break;
      }

    case FS_READ: {
        int fd = (gint32) rd32 (b, 1);
        guint32 count = rd32 (b, 2);
        gssize ret = -1;

        if (!fs_fd_known (self, fd))
          self->fs_errno = EBADF;
        else if (count > FS_CHUNK)
          self->fs_errno = EINVAL;
        memset (b, 0, LISTENER_SIZE);
        if (fs_fd_known (self, fd) && count <= FS_CHUNK &&
            (ret = read (fd, b + 4, count)) < 0)
          self->fs_errno = errno;
        wr32 (b, 0, FS_OPEN);
        wr32 (b, 4 + FS_CHUNK, (guint32) ret);
        break;
      }

    case FS_WRITE: {
        int fd = (gint32) rd32 (b, 1);
        guint32 count = rd32 (b + 8 + FS_CHUNK, 0);
        gssize ret = -1;

        if (!fs_fd_known (self, fd))
          self->fs_errno = EBADF;
        else if (count > FS_CHUNK)
          self->fs_errno = EINVAL;
        else if ((ret = write (fd, b + 8, count)) < 0)
          self->fs_errno = errno;
        fs_answer (b, FS_OPEN, (gint32) ret);
        break;
      }

    case FS_CLOSE: {
        int fd = (gint32) rd32 (b, 1);
        gint32 ret = -1;

        for (int i = 0; i < FS_MAX_FDS; i++)
          if (self->fs_fds[i] == fd && fd >= 0)
            {
              fsync (fd);
              close (fd);
              self->fs_fds[i] = -1;
              ret = 0;
            }
        if (ret)
          self->fs_errno = EBADF;
        fs_answer (b, FS_OPEN, ret);
        break;
      }

    case FS_ERRNO:
      fs_answer (b, FS_ERRNO, self->fs_errno);
      break;

    default:
      fp_warn ("fs op %#x not supported", op);
      self->fs_errno = ENOSYS;
      fs_answer (b, op, -1);
    }
}

static void
fs_close_all (FpiDeviceAir4cmoc *self)
{
  for (int i = 0; i < FS_MAX_FDS; i++)
    if (self->fs_fds[i] >= 0)
      {
        close (self->fs_fds[i]);
        self->fs_fds[i] = -1;
      }
}

/* ---- TA calls (worker thread only) ---------------------------------- */

/* Send {cmd, size, payload}; the answer is in self->abuf + 8. */
static gboolean
ta_call (FpiDeviceAir4cmoc *self, guint32 cmd, const void *payload,
         gsize plen, gsize size, GError **error)
{
  struct air4c_qsee_call c = { 0 };
  gsize len = 8 + MAX (plen, size);

  g_assert (len <= SEND_CAP);
  if (payload != self->abuf + 8)
    {
      memset (self->abuf + 8, 0, MAX (plen, size));
      if (plen)
        memcpy (self->abuf + 8, payload, plen);
    }
  wr32 (self->abuf, 0, cmd);
  wr32 (self->abuf, 4, size);

  c.buf = (guintptr) self->abuf;
  c.len = len;
  c.cap = SEND_CAP;
  c.lbuf = (guintptr) self->lbuf;
  c.lcap = LISTENER_SIZE;
  if (ioctl (self->fd, AIR4C_QSEE_SEND, &c) < 0)
    goto fail;
  while (c.state == 1)
    {
      if (c.lid == LISTENER_ID)
        {
          fs_handle (self, self->lbuf);
          c.lstatus = 0;
        }
      else
        {
          c.lstatus = 1;
        }
      c.llen = LISTENER_SIZE;
      if (ioctl (self->fd, AIR4C_QSEE_RESUME, &c) < 0)
        goto fail;
    }
  if (c.result != 0)
    {
      g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                   "command %#x: QSEE result %u", cmd, c.result);
      return FALSE;
    }
  return TRUE;

fail:
  self->broken = TRUE;
  g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL,
               "command %#x: %s", cmd, g_strerror (errno));
  return FALSE;
}

#define RSP(self) ((self)->abuf + 8)

static gboolean
ta_simple (FpiDeviceAir4cmoc *self, guint32 cmd, guint32 arg0, gsize size, GError **error)
{
  guint8 p[4];

  wr32 (p, 0, arg0);
  return ta_call (self, cmd, p, 4, size, error);
}

static gboolean
ta_set_group (FpiDeviceAir4cmoc *self, GError **error)
{
  guint8 p[SZ_GROUP] = { 0 };

  memcpy (p, self->config, sizeof (self->config));
  g_strlcpy ((char *) p + 60, STORE_DIR, FS_PATH_MAX);
  return ta_call (self, CMD_SET_GROUP, p, sizeof (p), SZ_GROUP, error);
}

static gboolean
ta_start (FpiDeviceAir4cmoc *self, GError **error)
{
  /* Stock service_init configuration (echoed back by the app). */
  static const guint32 service[10] = { 0xd, 1, 1, 1, 0, 0xc, 2, 0x384, 0, 0x12c };
  guint8 init[8], cfg[40];

  /* init: header of the stock blob; the keymaster key bytes are not needed. */
  wr32 (init, 0, 0x4007);
  wr32 (init, 4, 0x98);
  for (int i = 0; i < 10; i++)
    wr32 (cfg, 4 * i, service[i]);

  if (!ta_call (self, CMD_INIT, init, sizeof (init), SZ_INIT, error))
    return FALSE;
  if (!ta_call (self, CMD_CHIPID, NULL, 0, 12, error))
    return FALSE;
  if (rd32 (RSP (self), 0) != CHIP_ID)
    {
      g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED,
                   "unexpected chip id %#x", rd32 (RSP (self), 0));
      return FALSE;
    }
  if (!ta_call (self, CMD_SERVICE_INIT, cfg, sizeof (cfg), SZ_SERVICE, error))
    return FALSE;
  memcpy (self->config, RSP (self), sizeof (self->config));
  return ta_set_group (self, error) &&
         ta_call (self, CMD_GET_ENERGY, NULL, 0, 8, error) &&
         ta_call (self, CMD_DETECT_ENERGY, NULL, 0, SZ_DETECT_ENERGY, error) &&
         ta_call (self, CMD_CALC_IRQ, NULL, 0, 8, error) &&
         ta_simple (self, CMD_DB, 1, 8, error) &&
         ta_set_group (self, error) &&
         ta_call (self, CMD_AUTH_ID, NULL, 0, 12, error);
}

static GArray *
ta_enumerate (FpiDeviceAir4cmoc *self, GError **error)
{
  GArray *ids;
  guint32 n;

  if (!ta_call (self, CMD_ENUMERATE, NULL, 0, 32, error))
    return NULL;
  n = MIN (rd32 (RSP (self), 0), 5);
  ids = g_array_new (FALSE, FALSE, sizeof (guint32));
  for (guint32 i = 0; i < n; i++)
    {
      guint32 id = rd32 (RSP (self), 3 + i);
      g_array_append_val (ids, id);
    }
  return ids;
}

/* ---- main-context helpers -------------------------------------------- */

typedef struct
{
  FpDevice *dev;
  gint      kind;  /* 0 finger status, 1 enroll progress */
  gint      value;
  gboolean  retry;
} Report;

static gboolean
report_cb (gpointer data)
{
  Report *r = data;

  if (r->kind == 0)
    {
      fpi_device_report_finger_status_changes (r->dev,
                                               r->value ? FP_FINGER_STATUS_PRESENT : FP_FINGER_STATUS_NEEDED,
                                               r->value ? FP_FINGER_STATUS_NEEDED : FP_FINGER_STATUS_PRESENT);
    }
  else
    {
      FpPrint *print = NULL;

      fpi_device_get_enroll_data (r->dev, &print);
      fpi_device_enroll_progress (r->dev, r->value, r->retry ? NULL : print,
                                  r->retry ? fpi_device_retry_new (FP_DEVICE_RETRY_CENTER_FINGER) : NULL);
    }
  g_object_unref (r->dev);
  g_free (r);
  return G_SOURCE_REMOVE;
}

static void
report (FpiDeviceAir4cmoc *self, gint kind, gint value, gboolean retry)
{
  Report *r = g_new0 (Report, 1);

  r->dev = g_object_ref (FP_DEVICE (self));
  r->kind = kind;
  r->value = value;
  r->retry = retry;
  g_main_context_invoke (self->ctx, report_cb, r);
}

static gboolean
cancelled (GCancellable *c, GError **error)
{
  return g_cancellable_set_error_if_cancelled (c, error);
}

/* ---- touch waits ----------------------------------------------------- */

/* Main context: the worker parked, or the action ended, for a suspend. */
static void
pm_suspend_done (FpiDeviceAir4cmoc *self)
{
  if (!self->pm_pending)
    return;
  self->pm_pending = FALSE;
  g_message ("air4cmoc: suspend: action parked or finished");
  fpi_device_suspend_complete (FP_DEVICE (self), NULL);
}

static gboolean
pm_parked_cb (gpointer data)
{
  pm_suspend_done (data);
  return G_SOURCE_REMOVE;
}

static gboolean
pm_suspending (FpiDeviceAir4cmoc *self)
{
  gboolean s;

  g_mutex_lock (&self->pm_lock);
  s = self->pm_suspend;
  g_mutex_unlock (&self->pm_lock);
  return s;
}

/*
 * Worker: a suspend point. Called only between TA calls, at the top of every
 * finger wait. Parks while a system suspend is requested; a cancellation
 * (checked every 200 ms) ends the park, and the caller then sees it.
 */
static void
park (FpiDeviceAir4cmoc *self, GCancellable *c)
{
  gboolean parked = FALSE;

  g_mutex_lock (&self->pm_lock);
  if (self->pm_suspend)
    {
      parked = TRUE;
      g_main_context_invoke_full (self->ctx, G_PRIORITY_HIGH, pm_parked_cb,
                                  g_object_ref (self), g_object_unref);
      while (self->pm_suspend && !g_cancellable_is_cancelled (c))
        g_cond_wait_until (&self->pm_cond, &self->pm_lock,
                           g_get_monotonic_time () + 200 * G_TIME_SPAN_MILLISECOND);
    }
  g_mutex_unlock (&self->pm_lock);
  if (parked)
    g_message ("air4cmoc: action continues after resume");
}

static gboolean
wait_finger_enroll (FpiDeviceAir4cmoc *self, GCancellable *c, GError **error)
{
  int hits = 0;

  report (self, 0, 0, FALSE);
  while (hits < 3)
    {
      park (self, c);
      if (cancelled (c, error) ||
          !ta_call (self, CMD_DETECT_ENERGY, NULL, 0, SZ_DETECT_ENERGY, error))
        return FALSE;
      hits = rd32 (RSP (self), 1) == 1 ? hits + 1 : 0;
      if (hits < 3)
        g_usleep (POLL_US / 2);
    }
  report (self, 0, 1, FALSE);
  return TRUE;
}

static gboolean
wait_lift (FpiDeviceAir4cmoc *self, guint32 mode, GCancellable *c, GError **error)
{
  for (;;)
    {
      park (self, c);
      if (cancelled (c, error) || !ta_simple (self, CMD_DETECT, mode, SZ_DETECT, error))
        return FALSE;
      if (rd32 (RSP (self), 0) == 0)
        return TRUE;
      g_usleep (POLL_US);
    }
}

static void
kick_cb (GCancellable *c, gpointer data)
{
  FpiDeviceAir4cmoc *self = data;

  ioctl (self->fd, AIR4C_QSEE_IRQ_KICK);
}

/* Lift wait owed by the previous action, so one long press is never matched twice. */
static gboolean
settle_finger (FpiDeviceAir4cmoc *self, GCancellable *c, GError **error)
{
  if (!self->need_lift)
    return TRUE;
  if (!wait_lift (self, 1, c, error))
    return FALSE;
  self->need_lift = FALSE;
  return TRUE;
}

/*
 * Stock HAL: d2 (no finger), db(1) puts the sensor in touch-detect mode,
 * wait for the IRQ, then f6 refresh_caliline and d2. Without the IRQ it
 * comes back every 2 s anyway (db + f6, the stock refresh timer).
 */
static gboolean
wait_finger_verify (FpiDeviceAir4cmoc *self, GCancellable *c, GError **error)
{
  gint64 last_cal = 0;
  gulong handler = 0;
  gboolean ok = FALSE;

  if (!settle_finger (self, c, error) || !ta_call (self, CMD_E4, NULL, 0, 8, error))
    return FALSE;
  report (self, 0, 0, FALSE);
  if (self->irq_ok && c)
    handler = g_cancellable_connect (c, G_CALLBACK (kick_cb), self, NULL);
  for (;;)
    {
      park (self, c);
      if (cancelled (c, error))
        goto out;
      if (!ta_simple (self, CMD_DETECT, 0, SZ_DETECT, error))
        goto out;
      if (rd32 (RSP (self), 0) == 1)
        break;
      if (self->irq_ok)
        {
          struct air4c_qsee_wait w = { IRQ_WAIT_MS, 0 };

          if (ioctl (self->fd, AIR4C_QSEE_IRQ_ARM) < 0 || cancelled (c, error) ||
              !ta_simple (self, CMD_DB, 1, 8, error))
            goto out;
          /* A suspend kick before IRQ_ARM was cleared by it: look again. */
          if (pm_suspending (self))
            continue;
          if (ioctl (self->fd, AIR4C_QSEE_IRQ_WAIT, &w) == 0)
            fp_dbg ("touch interrupt (%u so far)", w.count);
          if (!ta_call (self, CMD_REFRESH_CALILINE, NULL, 0, 8, error))
            goto out;
          continue;
        }
      if (g_get_monotonic_time () - last_cal > 2 * G_USEC_PER_SEC)
        {
          if (!ta_simple (self, CMD_DB, 1, 8, error) ||
              !ta_call (self, CMD_REFRESH_CALILINE, NULL, 0, 8, error))
            goto out;
          last_cal = g_get_monotonic_time ();
        }
      g_usleep (POLL_US);
    }
  report (self, 0, 1, FALSE);
  ok = ta_simple (self, CMD_DETECT, 4, SZ_DETECT, error);
out:
  if (handler)
    g_cancellable_disconnect (c, handler);
  return ok;
}

/* ---- prints ----------------------------------------------------------- */

static FpPrint *
print_new (FpiDeviceAir4cmoc *self, guint32 fid)
{
  FpPrint *print = fp_print_new (FP_DEVICE (self));
  g_autofree char *desc = g_strdup_printf ("air4c finger %08x", fid);

  fpi_print_set_type (print, FPI_PRINT_RAW);
  fpi_print_set_device_stored (print, TRUE);
  g_object_set (print, "fpi-data", g_variant_new ("(u)", fid), "description", desc, NULL);
  return print;
}

static gboolean
print_fid (FpPrint *print, guint32 *fid)
{
  g_autoptr(GVariant) data = NULL;

  if (!print)
    return FALSE;
  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !g_variant_is_of_type (data, G_VARIANT_TYPE ("(u)")))
    return FALSE;
  g_variant_get (data, "(u)", fid);
  return TRUE;
}

/* ---- actions (worker threads) ---------------------------------------- */

/* Load the app and run the stock startup once; again only after a failed ioctl. */
static gboolean
session_start (FpiDeviceAir4cmoc *self, GError **error)
{
  const char *path = fpi_device_get_udev_data (FP_DEVICE (self), FPI_DEVICE_UDEV_SUBTYPE_MISC);
  struct air4c_qsee_load load = { .name = "mafp" };
  struct air4c_qsee_listener l = { LISTENER_ID, LISTENER_SIZE };
  gint64 t0 = g_get_monotonic_time ();

  if (self->started && !self->broken)
    return TRUE;
  /* Closing the device unregisters the listener and unloads the app. */
  if (self->fd >= 0)
    close (self->fd);
  self->fd = -1;
  fs_close_all (self);
  self->started = self->broken = self->need_lift = FALSE;

  if (g_mkdir_with_parents (STORE_DIR, 0700) < 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "%s: %s", STORE_DIR, g_strerror (errno));
      return FALSE;
    }
  self->fd = open (path ? path : "/dev/air4c-qsee", O_RDWR | O_CLOEXEC);
  if (self->fd < 0 || ioctl (self->fd, AIR4C_QSEE_LOAD, &load) < 0 ||
      ioctl (self->fd, AIR4C_QSEE_LISTEN, &l) < 0)
    {
      g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL,
                   "air4c-qsee: %s", g_strerror (errno));
      goto fail;
    }
  if (!ta_start (self, error))
    goto fail;
  self->irq_ok = ioctl (self->fd, AIR4C_QSEE_IRQ_ARM) == 0;
  self->started = TRUE;
  fp_info ("mafp app %u started in %d ms; touch interrupt %s", load.app_id,
           (int) ((g_get_monotonic_time () - t0) / 1000),
           self->irq_ok ? "in use" : "unavailable, polling");
  return TRUE;

fail:
  if (self->fd >= 0)
    close (self->fd);
  self->fd = -1;
  fs_close_all (self);
  return FALSE;
}

static void
open_worker (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  GError *error = NULL;

  if (session_start (src, &error))
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (task, error);
}

static void
enroll_worker (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  FpiDeviceAir4cmoc *self = src;
  GError *error = NULL;
  guint8 tok[72] = { 0 };
  guint32 challenge, fid;
  guint64 v;
  int done = 0;

  if (!settle_finger (self, c, &error) ||
      !ta_call (self, CMD_PRE_ENROLL, NULL, 0, 8, &error))
    goto fail;
  challenge = rd32 (RSP (self), 0);
  if (!ta_simple (self, CMD_DB, 1, 8, &error))
    goto fail;

  /* hw_auth_token_t with a zero HMAC: the app does not check it. */
  v = GUINT64_TO_LE ((guint64) (gint64) (gint32) challenge);
  memcpy (tok + 1, &v, 8);
  v = GUINT64_TO_LE (0x6169723463667030ull);
  memcpy (tok + 9, &v, 8);
  tok[28] = 1;  /* authenticator type password, big endian */
  v = GUINT64_TO_BE ((guint64) (g_get_monotonic_time () / 1000));
  memcpy (tok + 29, &v, 8);
  if (!ta_call (self, CMD_ENROLL_START, tok, sizeof (tok), sizeof (tok), &error))
    goto fail;
  if (rd32 (RSP (self), 1) != 0)
    {
      error = fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO, "enroll_start refused: %#x",
                                        rd32 (RSP (self), 1));
      goto fail;
    }
  fid = rd32 (RSP (self), 0);
  if (!ta_call (self, CMD_E4, NULL, 0, 8, &error))
    goto fail;

  while (done < ENROLL_TIMES)
    {
      guint8 req[32] = { 0 };

      if (!wait_finger_enroll (self, c, &error))
        goto cancel;
      wr32 (req, 16, (guint32) time (NULL));
      if (!ta_call (self, CMD_DO_ENROLL, req, sizeof (req), SZ_DO_ENROLL, &error))
        goto cancel;
      if (rd32 (RSP (self), 1) != 0)
        {
          error = fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO, "do_enroll error %#x",
                                            rd32 (RSP (self), 1));
          goto cancel;
        }
      if (rd32 (RSP (self), 0) == 0)
        report (self, 1, ++done, FALSE);
      else
        report (self, 1, done, TRUE);
      if (!wait_lift (self, 1, c, &error))
        goto cancel;
    }
  if (!ta_call (self, CMD_ENROLL_FINISH, NULL, 0, 8, &error))
    goto fail;
  /* Interrupt recalibration and parameter save, as the stock HAL. */
  for (int i = 0; i < 10; i++)
    {
      if (!ta_simple (self, CMD_DETECT, 2, SZ_DETECT, &error) ||
          !ta_call (self, CMD_CALC_IRQ, NULL, 0, 8, &error) ||
          (i == 4 && !ta_set_group (self, &error)))
        goto fail;
    }
  if (!ta_call (self, CMD_SAVE_PARAS, NULL, 0, 8, &error))
    goto fail;
  fp_info ("enrolled finger %08x", fid);
  g_task_return_pointer (task, GUINT_TO_POINTER (fid), NULL);
  return;

cancel:
  ta_call (self, CMD_CANCEL, NULL, 0, 8, NULL);
fail:
  g_task_return_error (task, error);
}

/* Returns the matched finger ID, 0 for no match; G_IO_ERROR_AGAIN for a bad image. */
static void
match_worker (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  FpiDeviceAir4cmoc *self = src;
  GError *error = NULL;
  guint32 fid = 0, status = 0;

  if (!wait_finger_verify (self, c, &error))
    goto out;
  for (int attempt = 0; attempt < VERIFY_ATTEMPTS; attempt++)
    {
      guint8 req[32] = { 0 };

      wr32 (req, 12, VERIFY_ATTEMPTS - 1 - attempt);
      wr32 (req, 16, (guint32) time (NULL));
      if (!ta_call (self, CMD_VERIFY, req, sizeof (req), SZ_VERIFY, &error))
        goto out;
      fid = rd32 (RSP (self), 1);
      status = rd32 (RSP (self), 2);
      if (status == 0 && fid)
        {
          /* The stock HAL sends d6 with the verify answer still in the buffer. */
          ta_call (self, CMD_UPDATE_AUTH, RSP (self), 0, 4, NULL);
          break;
        }
      fid = 0;
      if (attempt + 1 < VERIFY_ATTEMPTS)
        {
          if (!ta_simple (self, CMD_DETECT, 4, SZ_DETECT, &error))
            goto out;
          if (rd32 (RSP (self), 0) != 1)
            break;  /* finger gone */
        }
    }
  if (!fid && status == VERIFY_BAD_IMAGE)
    error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_AGAIN, "bad image");

out:
  if (error && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_AGAIN))
    ta_call (self, CMD_CANCEL, NULL, 0, 8, NULL);
  /* Report now; the next action waits for the lift. */
  self->need_lift = TRUE;
  if (error)
    g_task_return_error (task, error);
  else
    g_task_return_pointer (task, GUINT_TO_POINTER (fid), NULL);
}

static void
list_worker (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  GError *error = NULL;
  GArray *ids = ta_enumerate (src, &error);

  if (!ids)
    g_task_return_error (task, error);
  else
    g_task_return_pointer (task, ids, (GDestroyNotify) g_array_unref);
}

static void
delete_worker (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  FpiDeviceAir4cmoc *self = src;
  GError *error = NULL;
  g_autoptr(GArray) ids = NULL;
  guint32 want = GPOINTER_TO_UINT (data);

  /* want == 0: remove every finger (clear_storage). */
  if (!(ids = ta_enumerate (self, &error)))
    goto fail;
  for (guint i = 0; i < ids->len; i++)
    {
      guint32 id = g_array_index (ids, guint32, i);
      guint8 p[4];

      if (want && id != want)
        continue;
      wr32 (p, 0, id);
      if (!ta_call (self, CMD_REMOVE, p, 4, 32, &error))
        goto fail;
      fp_info ("removed finger %08x", id);
    }
  g_task_return_boolean (task, TRUE);
  return;

fail:
  g_task_return_error (task, error);
}

typedef struct
{
  GTaskThreadFunc fn;
  gpointer        data;
} Job;

static void
job_thread (GTask *task, gpointer src, gpointer td, GCancellable *c)
{
  FpiDeviceAir4cmoc *self = src;
  Job *job = td;

  g_mutex_lock (&self->lock);
  job->fn (task, src, job->data, c);
  g_mutex_unlock (&self->lock);
}

static void
run_with (FpiDeviceAir4cmoc *self, GCancellable *c, GTaskThreadFunc fn, gpointer data,
          GAsyncReadyCallback done)
{
  g_autoptr(GTask) task = g_task_new (self, c, done, NULL);
  Job *job = g_new0 (Job, 1);

  job->fn = fn;
  job->data = data;
  g_task_set_task_data (task, job, g_free);
  g_task_run_in_thread (task, job_thread);
}

static void
run (FpiDeviceAir4cmoc *self, GTaskThreadFunc fn, gpointer data, GAsyncReadyCallback done)
{
  run_with (self, fpi_device_get_cancellable (FP_DEVICE (self)), fn, data, done);
}

/* ---- completions (main context) -------------------------------------- */

/*
 * An action ended: no worker is left to park. Clear the request (resume is
 * not called for a finished action) and complete a suspend still owed.
 */
static void
pm_action_ended (FpiDeviceAir4cmoc *self)
{
  g_mutex_lock (&self->pm_lock);
  self->pm_suspend = FALSE;
  g_mutex_unlock (&self->pm_lock);
  pm_suspend_done (self);
}

static void
open_done (GObject *src, GAsyncResult *res, gpointer u)
{
  GError *error = NULL;

  g_task_propagate_boolean (G_TASK (res), &error);
  fpi_device_open_complete (FP_DEVICE (src), error);
}

static void
enroll_done (GObject *src, GAsyncResult *res, gpointer u)
{
  FpDevice *dev = FP_DEVICE (src);
  GError *error = NULL;
  guint32 fid = GPOINTER_TO_UINT (g_task_propagate_pointer (G_TASK (res), &error));
  FpPrint *print = NULL;

  if (error)
    {
      fpi_device_enroll_complete (dev, NULL, error);
      pm_action_ended (FPI_DEVICE_AIR4CMOC (dev));
      return;
    }
  fpi_device_get_enroll_data (dev, &print);
  fpi_print_set_type (print, FPI_PRINT_RAW);
  fpi_print_set_device_stored (print, TRUE);
  g_object_set (print, "fpi-data", g_variant_new ("(u)", fid), NULL);
  fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
  pm_action_ended (FPI_DEVICE_AIR4CMOC (dev));
}

static void
match_done (GObject *src, GAsyncResult *res, gpointer u)
{
  FpDevice *dev = FP_DEVICE (src);
  GError *error = NULL;
  guint32 fid = GPOINTER_TO_UINT (g_task_propagate_pointer (G_TASK (res), &error));
  FpiDeviceAction action = fpi_device_get_current_action (dev);

  if (error && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_AGAIN))
    {
      g_clear_error (&error);
      if (action == FPI_DEVICE_ACTION_VERIFY)
        fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL,
                                  fpi_device_retry_new (FP_DEVICE_RETRY_GENERAL));
      else
        fpi_device_identify_report (dev, NULL, NULL,
                                    fpi_device_retry_new (FP_DEVICE_RETRY_GENERAL));
    }
  else if (!error && action == FPI_DEVICE_ACTION_VERIFY)
    {
      FpPrint *want = NULL;
      guint32 want_fid = 0;

      fpi_device_get_verify_data (dev, &want);
      fpi_device_verify_report (dev,
                                fid && print_fid (want, &want_fid) && want_fid == fid ?
                                FPI_MATCH_SUCCESS : FPI_MATCH_FAIL,
                                NULL, NULL);
    }
  else if (!error)
    {
      GPtrArray *gallery = NULL;
      FpPrint *match = NULL;

      fpi_device_get_identify_data (dev, &gallery);
      for (guint i = 0; fid && gallery && i < gallery->len; i++)
        {
          guint32 f;

          if (print_fid (g_ptr_array_index (gallery, i), &f) && f == fid)
            {
              match = g_ptr_array_index (gallery, i);
              break;
            }
        }
      fpi_device_identify_report (dev, match, NULL, NULL);
    }

  if (action == FPI_DEVICE_ACTION_VERIFY)
    fpi_device_verify_complete (dev, error);
  else
    fpi_device_identify_complete (dev, error);
  pm_action_ended (FPI_DEVICE_AIR4CMOC (dev));
}

static void
list_done (GObject *src, GAsyncResult *res, gpointer u)
{
  FpiDeviceAir4cmoc *self = FPI_DEVICE_AIR4CMOC (src);
  GError *error = NULL;
  g_autoptr(GArray) ids = g_task_propagate_pointer (G_TASK (res), &error);
  GPtrArray *prints;

  if (error)
    {
      fpi_device_list_complete (FP_DEVICE (self), NULL, error);
      return;
    }
  prints = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < ids->len; i++)
    g_ptr_array_add (prints, print_new (self, g_array_index (ids, guint32, i)));
  fpi_device_list_complete (FP_DEVICE (self), prints, NULL);
}

static void
delete_done (GObject *src, GAsyncResult *res, gpointer u)
{
  FpDevice *dev = FP_DEVICE (src);
  GError *error = NULL;

  g_task_propagate_boolean (G_TASK (res), &error);
  if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_CLEAR_STORAGE)
    fpi_device_clear_storage_complete (dev, error);
  else
    fpi_device_delete_complete (dev, error);
}

/* ---- FpDevice vfuncs -------------------------------------------------- */

static void
warm_done (GObject *src, GAsyncResult *res, gpointer u)
{
  g_autoptr(GError) error = NULL;

  if (!g_task_propagate_boolean (G_TASK (res), &error))
    fp_warn ("startup at probe failed (retried on open): %s", error->message);
}

/* Start the app as soon as fprintd finds the device, not at the first claim. */
static void
air4c_probe (FpDevice *dev)
{
  FpiDeviceAir4cmoc *self = FPI_DEVICE_AIR4CMOC (dev);

  if (!self->ctx)
    {
      self->ctx = g_main_context_ref_thread_default ();
      self->abuf = g_malloc0 (SEND_CAP);
      self->lbuf = g_malloc0 (LISTENER_SIZE);
    }
  run_with (self, NULL, open_worker, NULL, warm_done);
  fpi_device_probe_complete (dev, NULL, NULL, NULL);
}

static void
air4c_open (FpDevice *dev)
{
  /* Waits for the probe-time startup if it is still running. */
  run (FPI_DEVICE_AIR4CMOC (dev), open_worker, NULL, open_done);
}

static void
air4c_close (FpDevice *dev)
{
  /* The app stays loaded; every action has already finished or cancelled. */
  fpi_device_close_complete (dev, NULL);
}

/* Only called with an enroll, verify or identify running (libfprint waits
 * for the short actions itself). */
static void
air4c_suspend (FpDevice *dev)
{
  FpiDeviceAir4cmoc *self = FPI_DEVICE_AIR4CMOC (dev);

  g_mutex_lock (&self->pm_lock);
  self->pm_suspend = TRUE;
  g_mutex_unlock (&self->pm_lock);
  self->pm_pending = TRUE;
  /* End a touch wait now rather than at its 2 s timeout. */
  if (self->irq_ok && self->fd >= 0)
    ioctl (self->fd, AIR4C_QSEE_IRQ_KICK);
}

static void
air4c_resume (FpDevice *dev)
{
  FpiDeviceAir4cmoc *self = FPI_DEVICE_AIR4CMOC (dev);

  g_mutex_lock (&self->pm_lock);
  self->pm_suspend = FALSE;
  g_cond_broadcast (&self->pm_cond);
  g_mutex_unlock (&self->pm_lock);
  fpi_device_resume_complete (dev, NULL);
}

static void
air4c_dispose (GObject *obj)
{
  FpiDeviceAir4cmoc *self = FPI_DEVICE_AIR4CMOC (obj);

  if (self->fd >= 0)
    close (self->fd);
  self->fd = -1;
  fs_close_all (self);
  g_clear_pointer (&self->abuf, g_free);
  g_clear_pointer (&self->lbuf, g_free);
  g_clear_pointer (&self->ctx, g_main_context_unref);
  G_OBJECT_CLASS (fpi_device_air4cmoc_parent_class)->dispose (obj);
}

static void
air4c_finalize (GObject *obj)
{
  g_mutex_clear (&FPI_DEVICE_AIR4CMOC (obj)->lock);
  g_mutex_clear (&FPI_DEVICE_AIR4CMOC (obj)->pm_lock);
  g_cond_clear (&FPI_DEVICE_AIR4CMOC (obj)->pm_cond);
  G_OBJECT_CLASS (fpi_device_air4cmoc_parent_class)->finalize (obj);
}

static void
air4c_enroll (FpDevice *dev)
{
  run (FPI_DEVICE_AIR4CMOC (dev), enroll_worker, NULL, enroll_done);
}

static void
air4c_match (FpDevice *dev)
{
  run (FPI_DEVICE_AIR4CMOC (dev), match_worker, NULL, match_done);
}

static void
air4c_list (FpDevice *dev)
{
  run (FPI_DEVICE_AIR4CMOC (dev), list_worker, NULL, list_done);
}

static void
air4c_delete (FpDevice *dev)
{
  FpPrint *print = NULL;
  guint32 fid = 0;

  fpi_device_get_delete_data (dev, &print);
  if (!print_fid (print, &fid) || fid == 0)
    {
      fpi_device_delete_complete (dev, fpi_device_error_new (FP_DEVICE_ERROR_DATA_INVALID));
      return;
    }
  run (FPI_DEVICE_AIR4CMOC (dev), delete_worker, GUINT_TO_POINTER (fid), delete_done);
}

static void
air4c_clear_storage (FpDevice *dev)
{
  run (FPI_DEVICE_AIR4CMOC (dev), delete_worker, GUINT_TO_POINTER (0), delete_done);
}

static void
fpi_device_air4cmoc_init (FpiDeviceAir4cmoc *self)
{
  self->fd = -1;
  g_mutex_init (&self->lock);
  g_mutex_init (&self->pm_lock);
  g_cond_init (&self->pm_cond);
  for (int i = 0; i < FS_MAX_FDS; i++)
    self->fs_fds[i] = -1;
}

static const FpIdEntry id_table[] = {
  { .udev_types = FPI_DEVICE_UDEV_SUBTYPE_MISC, .misc_name = "air4c-qsee" },
  { .udev_types = 0 },
};

static void
fpi_device_air4cmoc_class_init (FpiDeviceAir4cmocClass *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);
  GObjectClass *obj_class = G_OBJECT_CLASS (klass);

  obj_class->dispose = air4c_dispose;
  obj_class->finalize = air4c_finalize;

  dev_class->id = FP_COMPONENT;
  dev_class->full_name = "BOOX Note Air 4C (MicroArray, TrustZone)";
  dev_class->type = FP_DEVICE_TYPE_UDEV;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = ENROLL_TIMES;
  dev_class->temp_hot_seconds = -1;

  dev_class->probe = air4c_probe;
  dev_class->open = air4c_open;
  dev_class->close = air4c_close;
  dev_class->enroll = air4c_enroll;
  dev_class->verify = air4c_match;
  dev_class->identify = air4c_match;
  dev_class->list = air4c_list;
  dev_class->delete = air4c_delete;
  dev_class->clear_storage = air4c_clear_storage;
  dev_class->suspend = air4c_suspend;
  dev_class->resume = air4c_resume;

  fpi_device_class_auto_initialize_features (dev_class);
}
