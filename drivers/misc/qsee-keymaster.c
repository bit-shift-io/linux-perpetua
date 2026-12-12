// SPDX-License-Identifier: GPL-2.0-only
/*
 * qsee-keymaster - the normal world's side of the keymaster64 trusted
 * application, which the bootloader loads on phones such as the Pixel 5a.
 *
 *   /dev/qsee_keymaster  the commands a PIN provider and a fingerprint
 *                        provider send it: Gatekeeper enroll and verify,
 *                        and the wrapped key that checks the tokens. The
 *                        kernel resolves the application by name and builds
 *                        each request; see uapi/linux/qsee_keymaster.h.
 *   /dev/qsee_rpmb       its RPMB listener (0x2000): keymaster64 keeps its
 *                        store in RPMB, and one userspace proxy carries the
 *                        frames to the UFS RPMB LUN. read() returns the
 *                        pending request, write() the answered buffer.
 *
 * RPMB request shape (from the captured traffic): a 24-byte header
 *   {u32 cmd, u32 blocks, u32 frame_bytes, u32 frame_offset, u32 flags,
 *    u32 blocks2}
 * followed at +frame_offset by the RPMB frames. cmd 0x102 = read,
 * 0x103 = write; the header arrives alone first (a "prepare" round) and
 * again with the frames. The proxy's answer is header-shaped too: result at
 * +4, transferred byte count at +8, response frame offset (20) at +0xc, and
 * the response frames at +0x14.
 *
 * keymaster64 answers the commands here with {s32 status, u32 offset,
 * u32 length} and the payload at offset.
 */
#include <linux/completion.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <uapi/linux/qsee_keymaster.h>

#define KM_APP_NAME		"keymaster64"
#define KM_REQ_SIZE		SZ_16K
#define KM_RSP_SIZE		40960

#define KM_CMD_GET_VERSION	0x200
#define KM_CMD_AUTH_TOKEN_KEY	0x205
#define KM_CMD_SET_VERSION	0x207
#define KM_CMD_GK_ENROLL	0x1001
#define KM_CMD_GK_VERIFY	0x1002

#define RPMB_LISTENER_ID	0x2000
#define RPMB_BUF_SIZE		0xa000
#define RPMB_TIMEOUT_MS		10000

struct qsee_km {
	struct device *dev;
	struct qcom_tzmem_pool *pool;

	/* The commands: one at a time, built and answered under @lock. */
	struct miscdevice km_misc;
	struct mutex lock;	/* one command at a time in req/rsp */
	void *req, *rsp;
	u32 app_id;

	/* The RPMB listener. */
	struct miscdevice rpmb_misc;
	struct mutex rpmb_lock;	/* the request's state and buffer */
	void *rpmb_buf;
	bool pending, taken, open, removing;
	int rpmb_status;
	wait_queue_head_t rpmb_wq;
	struct completion rpmb_done;
};

/*
 * Sends the request built in km->req and checks the reply's header. Called
 * with km->lock held.
 */
static int km_send(struct qsee_km *km, size_t req_size, s32 *status)
{
	int ret;

	if (!km->app_id) {
		ret = qcom_scm_qseecom_app_get_id(KM_APP_NAME, &km->app_id);
		if (ret || !km->app_id) {
			km->app_id = 0;
			return ret ?: -ENODEV;
		}
	}

	memset(km->rsp, 0, KM_RSP_SIZE);
	ret = qcom_scm_qseecom_app_send(km->app_id, km->req, req_size,
					km->rsp, KM_RSP_SIZE);
	if (ret)
		return ret;
	*status = *(s32 *)km->rsp;
	return 0;
}

/* The payload of a successful reply, bounded by the reply buffer. */
static int km_payload(struct qsee_km *km, const u8 **data, u32 *len)
{
	u32 off = ((u32 *)km->rsp)[1];
	u32 n = ((u32 *)km->rsp)[2];

	if (off > KM_RSP_SIZE || n > KM_RSP_SIZE - off)
		return -EBADMSG;
	*data = (u8 *)km->rsp + off;
	*len = n;
	return 0;
}

static int km_copy_in(struct qsee_km *km, u32 off, u64 uptr, u32 len)
{
	if (!len)
		return 0;
	if (off > KM_REQ_SIZE || len > KM_REQ_SIZE - off)
		return -EMSGSIZE;
	if (copy_from_user((u8 *)km->req + off, u64_to_user_ptr(uptr), len))
		return -EFAULT;
	return 0;
}

static void km_clear(struct qsee_km *km)
{
	memzero_explicit(km->req, KM_REQ_SIZE);
	memzero_explicit(km->rsp, KM_RSP_SIZE);
}

static int km_gk_enroll(struct qsee_km *km, void __user *uarg)
{
	struct qsee_km_gk_enroll a;
	u32 *w = km->req;
	u32 hdl_off = 32, pw_off, new_off, len;
	const u8 *data;
	int ret;

	if (copy_from_user(&a, uarg, sizeof(a)))
		return -EFAULT;
	if (a.reserved || a.current_handle_len > QSEE_KM_HANDLE_MAX ||
	    a.current_password_len > QSEE_KM_PASSWORD_MAX ||
	    a.desired_password_len > QSEE_KM_PASSWORD_MAX)
		return -EINVAL;

	/*
	 * {cmd, uid, handle off/len, current password off/len, desired
	 * password off/len} and the three buffers. A first enrollment carries
	 * no handle and no current password, and zero offsets for them.
	 */
	pw_off = hdl_off + a.current_handle_len;
	new_off = pw_off + a.current_password_len;

	mutex_lock(&km->lock);
	memset(km->req, 0, KM_REQ_SIZE);
	w[0] = KM_CMD_GK_ENROLL;
	w[1] = a.uid;
	w[2] = a.current_handle_len ? hdl_off : 0;
	w[3] = a.current_handle_len;
	w[4] = a.current_password_len ? pw_off : 0;
	w[5] = a.current_password_len;
	w[6] = new_off;
	w[7] = a.desired_password_len;
	ret = km_copy_in(km, hdl_off, a.current_handle, a.current_handle_len) ?:
	      km_copy_in(km, pw_off, a.current_password, a.current_password_len) ?:
	      km_copy_in(km, new_off, a.desired_password, a.desired_password_len) ?:
	      km_send(km, new_off + a.desired_password_len, &a.status);
	a.handle_len = 0;
	if (!ret && !a.status) {
		ret = km_payload(km, &data, &len);
		if (!ret && len > a.handle_cap)
			ret = -ENOSPC;
		if (!ret && copy_to_user(u64_to_user_ptr(a.handle), data, len))
			ret = -EFAULT;
		if (!ret)
			a.handle_len = len;
	}
	km_clear(km);
	mutex_unlock(&km->lock);

	if (!ret && copy_to_user(uarg, &a, sizeof(a)))
		ret = -EFAULT;
	return ret;
}

static int km_gk_verify(struct qsee_km *km, void __user *uarg)
{
	struct qsee_km_gk_verify a;
	u32 *w = km->req;
	u32 hdl_off = 32, pw_off, len;
	const u8 *data;
	int ret;

	if (copy_from_user(&a, uarg, sizeof(a)))
		return -EFAULT;
	if (memchr_inv(a.reserved, 0, sizeof(a.reserved)) ||
	    !a.handle_len || a.handle_len > QSEE_KM_HANDLE_MAX ||
	    a.password_len > QSEE_KM_PASSWORD_MAX)
		return -EINVAL;

	/* {cmd, uid, u64 challenge, handle off/len, password off/len}. */
	pw_off = hdl_off + a.handle_len;

	mutex_lock(&km->lock);
	memset(km->req, 0, KM_REQ_SIZE);
	w[0] = KM_CMD_GK_VERIFY;
	w[1] = a.uid;
	memcpy(&w[2], &a.challenge, sizeof(a.challenge));
	w[4] = hdl_off;
	w[5] = a.handle_len;
	w[6] = pw_off;
	w[7] = a.password_len;
	ret = km_copy_in(km, hdl_off, a.handle, a.handle_len) ?:
	      km_copy_in(km, pw_off, a.password, a.password_len) ?:
	      km_send(km, pw_off + a.password_len, &a.status);
	memset(a.token, 0, sizeof(a.token));
	if (!ret && !a.status) {
		ret = km_payload(km, &data, &len);
		if (!ret && len != QSEE_KM_HAT_SIZE)
			ret = -EBADMSG;
		if (!ret)
			memcpy(a.token, data, QSEE_KM_HAT_SIZE);
	}
	km_clear(km);
	mutex_unlock(&km->lock);

	if (!ret && copy_to_user(uarg, &a, sizeof(a)))
		ret = -EFAULT;
	memzero_explicit(&a, sizeof(a));
	return ret;
}

/*
 * The key keymaster64 signs tokens with, wrapped for another trusted
 * application (the fingerprint application unwraps it). keymaster64 hands
 * it out after the version handshake its HAL runs first; its reply carries
 * the length at +8 and the key at +12.
 */
static int km_auth_token_key(struct qsee_km *km, void __user *uarg)
{
	static const u32 set_version[] = { KM_CMD_SET_VERSION, 4, 5, 4, 5, 0 };
	struct qsee_km_auth_token_key a;
	u32 *w = km->req;
	u32 len;
	int ret;

	if (copy_from_user(&a, uarg, sizeof(a)))
		return -EFAULT;
	if (a.reserved)
		return -EINVAL;

	mutex_lock(&km->lock);
	memset(km->req, 0, KM_REQ_SIZE);
	w[0] = KM_CMD_GET_VERSION;
	ret = km_send(km, sizeof(u32), &a.status);
	if (!ret && !a.status) {
		memcpy(km->req, set_version, sizeof(set_version));
		ret = km_send(km, sizeof(set_version), &a.status);
	}
	if (!ret && !a.status) {
		w[0] = KM_CMD_AUTH_TOKEN_KEY;
		w[1] = 2;
		ret = km_send(km, 2 * sizeof(u32), &a.status);
	}
	a.blob_len = 0;
	if (!ret && !a.status) {
		len = ((u32 *)km->rsp)[2];
		if (len > QSEE_KM_BLOB_MAX || len > KM_RSP_SIZE - 12)
			ret = -EBADMSG;
		else if (len > a.blob_cap)
			ret = -ENOSPC;
		else if (copy_to_user(u64_to_user_ptr(a.blob),
				      (u8 *)km->rsp + 12, len))
			ret = -EFAULT;
		else
			a.blob_len = len;
	}
	km_clear(km);
	mutex_unlock(&km->lock);

	if (!ret && copy_to_user(uarg, &a, sizeof(a)))
		ret = -EFAULT;
	return ret;
}

static long km_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qsee_km *km = container_of(file->private_data, struct qsee_km,
					  km_misc);
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case QSEE_KM_GK_ENROLL:
		return km_gk_enroll(km, uarg);
	case QSEE_KM_GK_VERIFY:
		return km_gk_verify(km, uarg);
	case QSEE_KM_AUTH_TOKEN_KEY:
		return km_auth_token_key(km, uarg);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations km_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = km_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

/*
 * The listener handler, called while keymaster64 waits in a QSEECOM call:
 * hand the request to the proxy and wait for its answer.
 */
static int rpmb_handler(u32 id, void *priv)
{
	struct qsee_km *km = priv;
	unsigned long left;
	int status;

	mutex_lock(&km->rpmb_lock);
	if (km->removing || !km->open) {
		mutex_unlock(&km->rpmb_lock);
		return -EIO;
	}
	reinit_completion(&km->rpmb_done);
	km->rpmb_status = -EIO;
	km->pending = true;
	km->taken = false;
	mutex_unlock(&km->rpmb_lock);
	wake_up(&km->rpmb_wq);

	left = wait_for_completion_timeout(&km->rpmb_done,
					   msecs_to_jiffies(RPMB_TIMEOUT_MS));
	mutex_lock(&km->rpmb_lock);
	km->pending = false;
	status = km->rpmb_status;
	mutex_unlock(&km->rpmb_lock);
	if (!left) {
		dev_warn(km->dev, "no RPMB answer in %d ms\n", RPMB_TIMEOUT_MS);
		return -ETIMEDOUT;
	}
	return status;
}

static struct qsee_km *rpmb_km(struct file *file)
{
	return container_of(file->private_data, struct qsee_km, rpmb_misc);
}

static int rpmb_open(struct inode *inode, struct file *file)
{
	struct qsee_km *km = rpmb_km(file);
	int ret = 0;

	mutex_lock(&km->rpmb_lock);
	if (km->open)
		ret = -EBUSY;
	else
		km->open = true;
	mutex_unlock(&km->rpmb_lock);
	return ret;
}

static int rpmb_release(struct inode *inode, struct file *file)
{
	struct qsee_km *km = rpmb_km(file);

	mutex_lock(&km->rpmb_lock);
	km->open = false;
	mutex_unlock(&km->rpmb_lock);
	/* A request in flight fails now, not at the timeout. */
	complete_all(&km->rpmb_done);
	return 0;
}

static bool rpmb_ready(struct qsee_km *km)
{
	return (km->pending && !km->taken) || km->removing;
}

static ssize_t rpmb_read(struct file *file, char __user *ubuf, size_t n,
			 loff_t *pos)
{
	struct qsee_km *km = rpmb_km(file);
	ssize_t ret;

	if (n < RPMB_BUF_SIZE)
		return -EINVAL;
	for (;;) {
		if (wait_event_interruptible(km->rpmb_wq, rpmb_ready(km)))
			return -ERESTARTSYS;
		mutex_lock(&km->rpmb_lock);
		if (km->removing) {
			ret = -ENODEV;
			break;
		}
		/* The request timed out between the wakeup and here. */
		if (!km->pending || km->taken) {
			mutex_unlock(&km->rpmb_lock);
			if (file->f_flags & O_NONBLOCK)
				return -EAGAIN;
			continue;
		}
		if (copy_to_user(ubuf, km->rpmb_buf, RPMB_BUF_SIZE)) {
			ret = -EFAULT;
			break;
		}
		km->taken = true;
		ret = RPMB_BUF_SIZE;
		break;
	}
	mutex_unlock(&km->rpmb_lock);
	return ret;
}

static ssize_t rpmb_write(struct file *file, const char __user *ubuf,
			  size_t n, loff_t *pos)
{
	struct qsee_km *km = rpmb_km(file);
	ssize_t ret = n;

	if (n < RPMB_BUF_SIZE)
		return -EINVAL;

	mutex_lock(&km->rpmb_lock);
	if (!km->pending || !km->taken) {
		ret = -EAGAIN;
	} else if (copy_from_user(km->rpmb_buf, ubuf, RPMB_BUF_SIZE)) {
		ret = -EFAULT;
	} else {
		km->pending = false;
		km->rpmb_status = 0;	/* the answer carries the outcome */
		complete(&km->rpmb_done);
	}
	mutex_unlock(&km->rpmb_lock);
	return ret;
}

static __poll_t rpmb_poll(struct file *file, poll_table *wait)
{
	struct qsee_km *km = rpmb_km(file);

	poll_wait(file, &km->rpmb_wq, wait);
	return rpmb_ready(km) ? EPOLLIN | EPOLLRDNORM : 0;
}

static const struct file_operations rpmb_fops = {
	.owner = THIS_MODULE,
	.open = rpmb_open,
	.release = rpmb_release,
	.read = rpmb_read,
	.write = rpmb_write,
	.poll = rpmb_poll,
	.llseek = noop_llseek,
};

static int qsee_km_probe(struct platform_device *pdev)
{
	struct qcom_tzmem_pool_config cfg = {
		.policy = QCOM_TZMEM_POLICY_STATIC,
		.initial_size = SZ_128K,
		.max_size = SZ_128K,
	};
	struct device *dev = &pdev->dev;
	struct qsee_km *km;
	int ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	km = devm_kzalloc(dev, sizeof(*km), GFP_KERNEL);
	if (!km)
		return -ENOMEM;
	km->dev = dev;
	mutex_init(&km->lock);
	mutex_init(&km->rpmb_lock);
	init_waitqueue_head(&km->rpmb_wq);
	init_completion(&km->rpmb_done);
	platform_set_drvdata(pdev, km);

	km->pool = devm_qcom_tzmem_pool_new(dev, &cfg);
	if (IS_ERR(km->pool))
		return dev_err_probe(dev, PTR_ERR(km->pool), "no tzmem pool\n");
	/* The listener buffer first, at the pool base, where it was tested. */
	km->rpmb_buf = qcom_tzmem_alloc(km->pool, RPMB_BUF_SIZE, GFP_KERNEL);
	km->req = qcom_tzmem_alloc(km->pool, KM_REQ_SIZE, GFP_KERNEL);
	km->rsp = qcom_tzmem_alloc(km->pool, KM_RSP_SIZE, GFP_KERNEL);
	if (!km->rpmb_buf || !km->req || !km->rsp) {
		ret = -ENOMEM;
		goto err_free;
	}

	km->rpmb_misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "qsee_rpmb",
		.fops = &rpmb_fops,
		.mode = 0600,
		.parent = dev,
	};
	ret = misc_register(&km->rpmb_misc);
	if (ret)
		goto err_free;

	/*
	 * Clear an entry an earlier load may have left in TZ: its unregister
	 * is refused while keymaster64 runs, and a stale id makes the
	 * registration fail with -EINVAL.
	 */
	qcom_scm_qseecom_listener_unregister(RPMB_LISTENER_ID);
	ret = qcom_scm_qseecom_listener_register(RPMB_LISTENER_ID,
						 qcom_tzmem_to_phys(km->rpmb_buf),
						 RPMB_BUF_SIZE, rpmb_handler, km);
	if (ret) {
		dev_err_probe(dev, ret, "cannot register the RPMB listener\n");
		goto err_rpmb;
	}

	km->km_misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "qsee_keymaster",
		.fops = &km_fops,
		.mode = 0600,
		.parent = dev,
	};
	ret = misc_register(&km->km_misc);
	if (ret)
		goto err_listener;
	return 0;

err_listener:
	qcom_scm_qseecom_listener_unregister(RPMB_LISTENER_ID);
err_rpmb:
	misc_deregister(&km->rpmb_misc);
err_free:
	qcom_tzmem_free(km->rsp);
	qcom_tzmem_free(km->req);
	qcom_tzmem_free(km->rpmb_buf);
	return ret;
}

static void qsee_km_remove(struct platform_device *pdev)
{
	struct qsee_km *km = platform_get_drvdata(pdev);

	misc_deregister(&km->km_misc);
	misc_deregister(&km->rpmb_misc);
	mutex_lock(&km->rpmb_lock);
	km->removing = true;
	mutex_unlock(&km->rpmb_lock);
	wake_up_all(&km->rpmb_wq);
	complete_all(&km->rpmb_done);
	qcom_scm_qseecom_listener_unregister(RPMB_LISTENER_ID);
	qcom_tzmem_free(km->rsp);
	qcom_tzmem_free(km->req);
	qcom_tzmem_free(km->rpmb_buf);
}

static const struct of_device_id qsee_km_of_match[] = {
	{ .compatible = "qcom,qsee-keymaster" },
	{ }
};
MODULE_DEVICE_TABLE(of, qsee_km_of_match);

static struct platform_driver qsee_km_driver = {
	.probe = qsee_km_probe,
	.remove = qsee_km_remove,
	.driver = {
		.name = "qsee-keymaster",
		.of_match_table = qsee_km_of_match,
		/*
		 * The files' module reference keeps the driver while they are
		 * open; an unbind through sysfs would not wait for them.
		 */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(qsee_km_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QSEECOM keymaster64 commands and RPMB listener");
MODULE_AUTHOR("Bronson Mathews");
