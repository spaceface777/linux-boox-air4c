// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOOX Note Air 4C fingerprint reader.
 *
 * Only a TrustZone app ("mafp") can talk to the sensor. /dev/air4c-qsee lets
 * libfprint load that app, send it commands, serve its file requests
 * (listener 10) and wait for the touch interrupt. One opener at a time;
 * closing the device unloads the app.
 */
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/freezer.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "qcom_scm.h"

#define APP		"mafp"
#define APP_PATH	"air4c-fp/" APP
#define LISTENER	10
#define MAX_SEGS	32
#define SEND_MAX	SZ_128K
#define LISTENER_MAX	SZ_64K
#define WAIT_MAX_MS	10000

/* TrustZone calls: owner, service, command */
#define TZ_APPS		48
#define TZ_OS		50
#define SVC_APP		1
#define SVC_LISTENER	2

enum { APP_START = 1, APP_SHUTDOWN = 2 };
enum { LISTENER_REGISTER = 1, LISTENER_UNREGISTER = 2, LISTENER_RESPOND = 3 };

#define RESULT_SUCCESS		0
#define RESULT_INCOMPLETE	1
#define RESULT_FAILURE		0xffffffff
#define TYPE_LISTENER		0xee02

/* Userspace interface, shared with the libfprint driver. */
struct air4c_qsee_load {
	char name[32];
	__u32 app_id;		/* out */
};

struct air4c_qsee_listener {
	__u32 id;
	__u32 size;
};

/*
 * SEND passes buf/len/cap, RESUME passes lbuf/llen/lstatus. On return,
 * state 0: the app finished, buf holds the answer. State 1: the app wants
 * a file operation, lbuf holds the request; answer it with RESUME.
 */
struct air4c_qsee_call {
	__u64 buf;
	__u32 len;
	__u32 cap;
	__u64 lbuf;
	__u32 lcap;
	__u32 llen;
	__u32 lstatus;
	__u32 state;
	__u32 lid;
	__u32 result;
};

struct air4c_qsee_wait {
	__u32 timeout_ms;
	__u32 count;
};

#define AIR4C_QSEE_LOAD		_IOWR(0xA4, 1, struct air4c_qsee_load)
#define AIR4C_QSEE_LISTEN	_IOW(0xA4, 2, struct air4c_qsee_listener)
#define AIR4C_QSEE_SEND		_IOWR(0xA4, 3, struct air4c_qsee_call)
#define AIR4C_QSEE_RESUME	_IOWR(0xA4, 4, struct air4c_qsee_call)
#define AIR4C_QSEE_IRQ_ARM	_IO(0xA4, 5)
#define AIR4C_QSEE_IRQ_WAIT	_IOWR(0xA4, 6, struct air4c_qsee_wait)
#define AIR4C_QSEE_IRQ_KICK	_IO(0xA4, 7)

/* There is one sensor and one opener, so one static state. */
static struct {
	struct mutex lock;	/* app and buffers, not the interrupt */
	struct qcom_tzmem_pool *pool;
	void *buf, *lbuf;
	u32 lsize, app_id;
	bool loaded, pending;

	int irq;
	wait_queue_head_t wq;
	atomic_t open, irqs, armed, kicked;
} fp;

static int tz_call(u32 owner, u32 svc, u32 cmd, u32 arginfo, const u64 *args,
		   struct qcom_scm_res *res)
{
	struct qcom_scm_desc desc = {
		.owner = owner, .svc = svc, .cmd = cmd, .arginfo = arginfo,
	};

	memcpy(desc.args, args, (arginfo & 0xf) * sizeof(*args));
	return qcom_scm_qseecom_raw_call(&desc, res);
}

static int tz_simple(u32 svc, u32 cmd, u32 arginfo, const u64 *args, u32 *data)
{
	struct qcom_scm_res res = {};
	int ret = tz_call(TZ_OS, svc, cmd, arginfo, args, &res);

	if (ret)
		return ret;
	if (data)
		*data = res.result[2];
	return res.result[0] == RESULT_SUCCESS ? 0 : -EIO;
}

static int listener_respond(u32 id, u32 status, struct qcom_scm_res *res)
{
	return tz_call(TZ_OS, SVC_LISTENER, LISTENER_RESPOND, QCOM_SCM_ARGS(2),
		       (u64[]){ id, status }, res);
}

/* TrustZone wants the .mdt header and all .bNN segments back to back. */
static int load_app(void)
{
	const struct firmware *fw[MAX_SEGS + 1] = {};
	struct qcom_tzmem_pool_config cfg = { .policy = QCOM_TZMEM_POLICY_STATIC };
	struct qcom_tzmem_pool *pool;
	size_t total = 0, pos = 0;
	int i, n = 1, ret;
	char name[32];
	void *img;

	for (i = 0; i < n; i++) {
		if (i)
			snprintf(name, sizeof(name), APP_PATH ".b%02d", i - 1);
		else
			strscpy(name, APP_PATH ".mdt");
		ret = request_firmware(&fw[i], name, NULL);
		if (ret)
			goto out;
		total += fw[i]->size;
		if (!i) {
			const struct elf32_hdr *hdr = (const void *)fw[0]->data;

			if (total < sizeof(struct elf64_hdr) ||
			    memcmp(hdr->e_ident, ELFMAG, SELFMAG)) {
				ret = -EINVAL;
				goto out;
			}
			n += hdr->e_ident[EI_CLASS] == ELFCLASS64 ?
				((const struct elf64_hdr *)hdr)->e_phnum : hdr->e_phnum;
			if (n > ARRAY_SIZE(fw)) {
				ret = -EINVAL;
				goto out;
			}
		}
	}

	cfg.initial_size = PAGE_ALIGN(total);
	pool = qcom_tzmem_pool_new(&cfg);
	if (IS_ERR(pool)) {
		ret = PTR_ERR(pool);
		goto out;
	}
	img = qcom_tzmem_alloc(pool, total, GFP_KERNEL);
	if (img) {
		for (i = 0; i < n; i++) {
			memcpy(img + pos, fw[i]->data, fw[i]->size);
			pos += fw[i]->size;
		}
		ret = tz_simple(SVC_APP, APP_START, QCOM_SCM_ARGS(3),
				(u64[]){ fw[0]->size, total, qcom_tzmem_to_phys(img) },
				&fp.app_id);
		fp.loaded = !ret;
		qcom_tzmem_free(img);
	} else {
		ret = -ENOMEM;
	}
	qcom_tzmem_pool_free(pool);
out:
	for (i = 0; i < ARRAY_SIZE(fw); i++)
		release_firmware(fw[i]);
	return ret;
}

static int listen(const struct air4c_qsee_listener *l)
{
	int ret;

	if (fp.lbuf || l->id != LISTENER || !l->size || l->size > LISTENER_MAX)
		return -EINVAL;
	fp.lbuf = qcom_tzmem_alloc(fp.pool, l->size, GFP_KERNEL);
	if (!fp.lbuf)
		return -ENOMEM;
	memset(fp.lbuf, 0, l->size);
	fp.lsize = l->size;
	ret = tz_simple(SVC_LISTENER, LISTENER_REGISTER,
			QCOM_SCM_ARGS(3, QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL),
			(u64[]){ LISTENER, qcom_tzmem_to_phys(fp.lbuf), l->size }, NULL);
	if (ret) {
		qcom_tzmem_free(fp.lbuf);
		fp.lbuf = NULL;
	}
	return ret;
}

/* Hand the outcome of a call to userspace: an answer or a file request. */
static int finish_call(struct qcom_scm_res *res, struct air4c_qsee_call *call)
{
	fp.pending = false;

	/* Requests for services we do not have fail, and the app goes on. */
	while (res->result[0] == RESULT_INCOMPLETE && res->result[1] == TYPE_LISTENER &&
	       (!fp.lbuf || res->result[2] != LISTENER)) {
		int ret = listener_respond(res->result[2], RESULT_FAILURE, res);

		if (ret)
			return ret;
		cond_resched();
	}

	call->result = res->result[0];
	if (res->result[0] == RESULT_SUCCESS) {
		call->state = 0;
		return copy_to_user(u64_to_user_ptr(call->buf), fp.buf,
				    min(call->cap, SEND_MAX)) ? -EFAULT : 0;
	}
	if (res->result[0] == RESULT_INCOMPLETE && res->result[1] == TYPE_LISTENER) {
		fp.pending = true;
		call->state = 1;
		call->lid = LISTENER;
		return copy_to_user(u64_to_user_ptr(call->lbuf), fp.lbuf,
				    min(call->lcap, fp.lsize)) ? -EFAULT : 0;
	}
	return -EIO;
}

static int send(struct air4c_qsee_call *call)
{
	struct qcom_scm_res res = {};
	u64 phys;
	int ret;

	if (!fp.loaded || fp.pending)
		return -EBUSY;
	if (call->len > call->cap || call->cap > SEND_MAX || call->cap < 8)
		return -EINVAL;
	memset(fp.buf, 0, call->cap);
	if (copy_from_user(fp.buf, u64_to_user_ptr(call->buf), call->len))
		return -EFAULT;

	phys = qcom_tzmem_to_phys(fp.buf);
	ret = tz_call(TZ_APPS, 0, 1,
		      QCOM_SCM_ARGS(5, QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL,
				    QCOM_SCM_RW, QCOM_SCM_VAL),
		      (u64[]){ fp.app_id, phys, call->cap, phys, call->cap }, &res);
	return ret ?: finish_call(&res, call);
}

static int resume_call(struct air4c_qsee_call *call)
{
	struct qcom_scm_res res = {};
	int ret;

	if (!fp.pending || call->llen > fp.lsize)
		return -EINVAL;
	if (copy_from_user(fp.lbuf, u64_to_user_ptr(call->lbuf), call->llen))
		return -EFAULT;
	ret = listener_respond(LISTENER, call->lstatus ? RESULT_FAILURE : 0, &res);
	return ret ?: finish_call(&res, call);
}

static irqreturn_t touch_irq(int irq, void *data)
{
	atomic_inc(&fp.irqs);
	wake_up_interruptible(&fp.wq);
	return IRQ_HANDLED;
}

/* Freezable, so that suspend does not cut a scan short. */
static int wait_touch(struct air4c_qsee_wait __user *u)
{
	struct air4c_qsee_wait w;
	long ret;

	if (copy_from_user(&w, u, sizeof(w)))
		return -EFAULT;
	if (!w.timeout_ms || w.timeout_ms > WAIT_MAX_MS)
		return -EINVAL;
	ret = wait_event_freezable_timeout(fp.wq,
			atomic_read(&fp.irqs) != atomic_read(&fp.armed) ||
			atomic_read(&fp.kicked), msecs_to_jiffies(w.timeout_ms));
	w.count = atomic_read(&fp.irqs);
	if (copy_to_user(u, &w, sizeof(w)))
		return -EFAULT;
	if (ret < 0)
		return -EINTR;
	if (w.count != atomic_read(&fp.armed))
		return 0;
	return atomic_read(&fp.kicked) ? -ECANCELED : -ETIMEDOUT;
}

static long air4c_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *u = (void __user *)arg;
	union {
		struct air4c_qsee_load load;
		struct air4c_qsee_listener listener;
		struct air4c_qsee_call call;
	} a;
	int ret;

	/* These must work while another thread is inside a call. */
	switch (cmd) {
	case AIR4C_QSEE_IRQ_ARM:
		atomic_set(&fp.kicked, 0);
		atomic_set(&fp.armed, atomic_read(&fp.irqs));
		return 0;
	case AIR4C_QSEE_IRQ_WAIT:
		return wait_touch(u);
	case AIR4C_QSEE_IRQ_KICK:
		atomic_set(&fp.kicked, 1);
		wake_up_interruptible(&fp.wq);
		return 0;
	case AIR4C_QSEE_LOAD:
	case AIR4C_QSEE_LISTEN:
	case AIR4C_QSEE_SEND:
	case AIR4C_QSEE_RESUME:
		break;
	default:
		return -ENOTTY;
	}

	if (copy_from_user(&a, u, _IOC_SIZE(cmd)))
		return -EFAULT;
	guard(mutex)(&fp.lock);
	switch (cmd) {
	case AIR4C_QSEE_LOAD:
		if (strncmp(a.load.name, APP, sizeof(a.load.name)))
			return -EPERM;
		ret = fp.loaded ? -EBUSY : load_app();
		a.load.app_id = fp.app_id;
		break;
	case AIR4C_QSEE_LISTEN:
		return listen(&a.listener);
	case AIR4C_QSEE_SEND:
		ret = send(&a.call);
		break;
	default:
		ret = resume_call(&a.call);
	}
	if (!ret && copy_to_user(u, &a, _IOC_SIZE(cmd)))
		ret = -EFAULT;
	return ret;
}

static int air4c_open(struct inode *inode, struct file *f)
{
	struct qcom_tzmem_pool_config cfg = {
		.policy = QCOM_TZMEM_POLICY_STATIC,
		.initial_size = SEND_MAX + LISTENER_MAX + 4 * PAGE_SIZE,
	};
	int ret;

	if (atomic_cmpxchg(&fp.open, 0, 1))
		return -EBUSY;
	fp.pool = qcom_tzmem_pool_new(&cfg);
	if (IS_ERR(fp.pool)) {
		ret = PTR_ERR(fp.pool);
		goto err;
	}
	fp.buf = qcom_tzmem_alloc(fp.pool, SEND_MAX, GFP_KERNEL);
	if (!fp.buf) {
		ret = -ENOMEM;
		goto err_pool;
	}
	atomic_set(&fp.kicked, 0);
	enable_irq(fp.irq);
	return 0;

err_pool:
	qcom_tzmem_pool_free(fp.pool);
err:
	atomic_set(&fp.open, 0);
	return ret;
}

static int air4c_release(struct inode *inode, struct file *f)
{
	struct qcom_scm_res res = {};

	disable_irq(fp.irq);
	mutex_lock(&fp.lock);
	/* Fail open file requests until the app has nothing left to do. */
	while (fp.pending) {
		fp.pending = !listener_respond(LISTENER, RESULT_FAILURE, &res) &&
			     res.result[0] == RESULT_INCOMPLETE;
		cond_resched();
	}
	if (fp.lbuf) {
		tz_simple(SVC_LISTENER, LISTENER_UNREGISTER, QCOM_SCM_ARGS(1),
			  (u64[]){ LISTENER }, NULL);
		qcom_tzmem_free(fp.lbuf);
		fp.lbuf = NULL;
	}
	if (fp.loaded)
		tz_simple(SVC_APP, APP_SHUTDOWN, QCOM_SCM_ARGS(1),
			  (u64[]){ fp.app_id }, NULL);
	fp.loaded = false;
	qcom_tzmem_free(fp.buf);
	qcom_tzmem_pool_free(fp.pool);
	mutex_unlock(&fp.lock);
	atomic_set(&fp.open, 0);
	return 0;
}

static const struct file_operations air4c_fops = {
	.owner = THIS_MODULE,
	.open = air4c_open,
	.release = air4c_release,
	.unlocked_ioctl = air4c_ioctl,
};

static struct miscdevice air4c_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "air4c-qsee",
	.fops = &air4c_fops,
	.mode = 0600,
};

static int air4c_probe(struct platform_device *pdev)
{
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;
	mutex_init(&fp.lock);
	init_waitqueue_head(&fp.wq);
	fp.irq = platform_get_irq(pdev, 0);
	if (fp.irq < 0)
		return fp.irq;
	ret = devm_request_irq(&pdev->dev, fp.irq, touch_irq, IRQF_NO_AUTOEN,
			       "air4c-fp", NULL);
	return ret ?: misc_register(&air4c_misc);
}

static void air4c_remove(struct platform_device *pdev)
{
	misc_deregister(&air4c_misc);
}

static const struct of_device_id air4c_of_match[] = {
	{ .compatible = "onyx,note-air-4c-fingerprint" },
	{}
};
MODULE_DEVICE_TABLE(of, air4c_of_match);

static struct platform_driver air4c_driver = {
	.driver = {
		.name = "air4c-qsee",
		.of_match_table = air4c_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = air4c_probe,
	.remove = air4c_remove,
};
module_platform_driver(air4c_driver);

MODULE_DESCRIPTION("BOOX Note Air 4C fingerprint reader");
MODULE_LICENSE("GPL");
