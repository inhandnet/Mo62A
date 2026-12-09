// SPDX-License-Identifier: GPL-2.0-only
/*
 * TPS6593-Q1 / TPS65931211 Q&A watchdog on the dedicated PMIC I2C2 interface.
 *
 * The PMIC watchdog needs three answer bytes inside window 1 and the fourth
 * inside window 2 of every sequence. With the maximum window codes a sequence
 * is about 141 ms long, too short for a user space daemon, so a kernel thread
 * answers the questions. User space keeps the watchdog alive through the
 * normal /dev/watchdog interface: when it stops pinging for "timeout" seconds
 * the thread stops answering and the PMIC resets the board after its
 * fail-counter thresholds (about 2 s with the reset defaults).
 *
 * Before system suspend the watchdog is put back into the Long Window and
 * held there with WD_PWRHOLD; it is restarted on resume.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/sched.h>
#include <linux/suspend.h>
#include <linux/wait.h>
#include <linux/watchdog.h>

#define WD_ANSWER	0x01
#define WD_QA_CNT	0x02
#define WD_WIN1		0x03
#define WD_WIN2		0x04
#define WD_LONGWIN	0x05
#define WD_MODE		0x06
#define WD_QA_CFG	0x07
#define WD_ERR		0x08
#define WD_THR		0x09
#define WD_FAIL		0x0a

#define MODE_RETURN_LW	BIT(0)
#define MODE_QA		BIT(1)
#define MODE_PWRHOLD	BIT(2)
#define ERR_RST_INT	BIT(7)
#define ERR_FAIL_INT	BIT(6)
#define ERR_LW_TIMEOUT	BIT(0)
#define FAIL_BAD_EVENT	BIT(6)
#define FAIL_FIRST_OK	BIT(5)
#define FAIL_CNT_MASK	GENMASK(3, 0)
#define THR_RST_EN	BIT(7)
#define THR_EN		BIT(6)

#define QA_CFG_DEFAULT	0x0a	/* WD_QA_FDBK = 0, the only feedback implemented */
#define WIN_CODE	0x7f	/* (0x7f + 1) * 0.55 ms = 70.4 ms nominal */
/* Window 1 is at most 73.9 ms, windows 1 + 2 are at least 133.8 ms. */
#define ANSWER0_AT_US	90000
#define ANSWER0_MIN_US	2000
#define HOLD_POLL_MS	10
#define HOLD_TIMEOUT_MS	500
#define REQ_TIMEOUT_MS	2000

#define DEFAULT_TIMEOUT	60

static unsigned int timeout;
module_param(timeout, uint, 0444);
MODULE_PARM_DESC(timeout, "User space heartbeat timeout in seconds (default 60)");

static bool nowayout = WATCHDOG_NOWAYOUT;
module_param(nowayout, bool, 0444);
MODULE_PARM_DESC(nowayout, "Watchdog cannot be stopped once started");

static bool resume_early;
module_param(resume_early, bool, 0444);
MODULE_PARM_DESC(resume_early,
		 "Pause/restart in the device suspend/resume callbacks instead of before freezing and after thawing tasks (default 0)");

struct tps_qa_wdt {
	struct i2c_client *client;
	struct watchdog_device wdd;
	struct task_struct *task;
	struct mutex req_lock;		/* serialises start/stop requests */
	wait_queue_head_t wq;
	bool want_run;
	bool running;			/* out of the Long Window and answered */
	bool in_sync;			/* t0 is the start of the current sequence */
	bool expired;
	bool pm_paused;
	int req_err;
	unsigned long req_gen;
	unsigned long done_gen;
	ktime_t t0;
	ktime_t deadline;
	unsigned long sequences;
	unsigned long resyncs;
	struct notifier_block pm_nb;
};

/* Reference answer for WD_QA_FDBK = 0 (TPS6593-Q1 datasheet, Figure 8-23). */
static u8 tps_qa_answer(u8 question, u8 cnt)
{
	u8 q0 = question & 1, q1 = (question >> 1) & 1;
	u8 q2 = (question >> 2) & 1, q3 = (question >> 3) & 1;
	u8 a0 = cnt & 1, a1 = (cnt >> 1) & 1;

	return (q0 ^ q3 ^ a1) |
	       (q0 ^ q2 ^ q1 ^ a1) << 1 |
	       (q0 ^ q3 ^ q1 ^ a1) << 2 |
	       (q2 ^ q0 ^ q3 ^ a1) << 3 |
	       (q1 ^ a0) << 4 |
	       (q3 ^ a0) << 5 |
	       (q0 ^ a0) << 6 |
	       (q2 ^ a0) << 7;
}

static int tps_read(struct tps_qa_wdt *w, u8 reg)
{
	return i2c_smbus_read_byte_data(w->client, reg);
}

static int tps_write(struct tps_qa_wdt *w, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(w->client, reg, val);
}

/* Write the answer byte the PMIC expects next; returns the answer count used. */
static int tps_qa_give(struct tps_qa_wdt *w, int expect)
{
	int v, cnt, ret;

	v = tps_read(w, WD_QA_CNT);
	if (v < 0)
		return v;
	cnt = (v >> 4) & 0x3;
	if (expect >= 0 && cnt != expect)
		return -EPROTO;
	ret = tps_write(w, WD_ANSWER, tps_qa_answer(v & 0xf, cnt));
	return ret < 0 ? ret : cnt;
}

/*
 * Finish the current sequence immediately. Costs at most one bad event and
 * leaves t0 at the start of a fresh sequence.
 */
static int tps_qa_flush(struct tps_qa_wdt *w)
{
	int i, cnt = -EPROTO;

	for (i = 0; i < 4; i++) {
		cnt = tps_qa_give(w, -1);
		if (cnt < 0)
			return cnt;
		if (cnt == 0)
			break;
	}
	if (cnt != 0)
		return -EPROTO;
	w->t0 = ktime_get();
	w->in_sync = true;
	return 0;
}

static int tps_qa_sequence(struct tps_qa_wdt *w)
{
	s64 wait_us;
	int expect, ret;

	for (expect = 3; expect >= 1; expect--) {
		ret = tps_qa_give(w, expect);
		if (ret < 0)
			return ret;
	}
	wait_us = ktime_us_delta(ktime_add_us(w->t0, ANSWER0_AT_US), ktime_get());
	if (wait_us < ANSWER0_MIN_US)
		return -ETIME;
	usleep_range(wait_us, wait_us + 500);
	ret = tps_qa_give(w, 0);
	if (ret < 0)
		return ret;
	w->t0 = ktime_get();
	w->sequences++;

	if (!(w->sequences % 64)) {
		int fail = tps_read(w, WD_FAIL), err = tps_read(w, WD_ERR);

		if (fail >= 0 && err >= 0 && ((fail & FAIL_CNT_MASK) || (err & ~ERR_LW_TIMEOUT)))
			dev_warn_ratelimited(&w->client->dev,
					     "bad events seen: FAIL=0x%02x ERR=0x%02x\n", fail, err);
		if (err > 0)
			tps_write(w, WD_ERR, err & ~(ERR_RST_INT | ERR_LW_TIMEOUT));
	}
	return 0;
}

/* Hold the watchdog in the Long Window; WD_PWRHOLD is only accepted there. */
static int tps_qa_hold(struct tps_qa_wdt *w)
{
	unsigned long end = jiffies + msecs_to_jiffies(HOLD_TIMEOUT_MS);
	int mode;

	do {
		if (tps_write(w, WD_MODE, MODE_QA | MODE_RETURN_LW | MODE_PWRHOLD) < 0)
			return -EIO;
		mode = tps_read(w, WD_MODE);
		if (mode >= 0 && (mode & MODE_PWRHOLD))
			return 0;
		msleep(HOLD_POLL_MS);
	} while (time_before(jiffies, end));
	return -ETIMEDOUT;
}

static int tps_qa_pause_hw(struct tps_qa_wdt *w)
{
	int ret;

	ret = tps_write(w, WD_MODE, MODE_QA | MODE_RETURN_LW);
	if (ret < 0)
		return ret;
	/* End the current sequence cleanly so the PMIC returns to the Long Window. */
	if (!w->in_sync || w->expired || tps_qa_sequence(w))
		tps_qa_flush(w);
	ret = tps_qa_hold(w);
	if (ret)
		dev_err(&w->client->dev, "failed to hold the PMIC watchdog: %d\n", ret);
	else
		dev_info(&w->client->dev, "PMIC watchdog paused after %lu sequences, %lu resyncs\n",
			 w->sequences, w->resyncs);
	return ret;
}

static int tps_qa_start_hw(struct tps_qa_wdt *w)
{
	int thr, ret;

	thr = tps_read(w, WD_THR);
	if (thr < 0)
		return thr;
	if ((thr & (THR_EN | THR_RST_EN)) != (THR_EN | THR_RST_EN)) {
		dev_err(&w->client->dev, "WD_EN/WD_RST_EN not set (THR=0x%02x)\n", thr);
		return -ENODEV;
	}
	/* Configuration registers are only writable inside the Long Window. */
	if (tps_write(w, WD_QA_CFG, QA_CFG_DEFAULT) < 0 ||
	    tps_write(w, WD_WIN1, WIN_CODE) < 0 || tps_write(w, WD_WIN2, WIN_CODE) < 0)
		return -EIO;
	if (tps_read(w, WD_QA_CFG) != QA_CFG_DEFAULT) {
		dev_err(&w->client->dev, "PMIC watchdog is not in the Long Window\n");
		return -EBUSY;
	}
	ret = tps_write(w, WD_MODE, MODE_QA);
	if (ret < 0)
		return ret;
	ret = tps_qa_flush(w);	/* four answers leave the Long Window */
	if (ret) {
		tps_qa_hold(w);
		return ret;
	}
	w->expired = false;
	dev_info(&w->client->dev, "PMIC watchdog started, timeout %u s\n", w->wdd.timeout);
	return 0;
}

static int tps_qa_thread(void *data)
{
	struct tps_qa_wdt *w = data;
	int ret;

	sched_set_fifo(current);
	while (!kthread_should_stop()) {
		bool want = READ_ONCE(w->want_run);
		unsigned long gen = READ_ONCE(w->req_gen);

		if (want != w->running) {
			ret = want ? tps_qa_start_hw(w) : tps_qa_pause_hw(w);
			if (!ret)
				w->running = want;
			else
				WRITE_ONCE(w->want_run, w->running);	/* no retry loop */
			w->req_err = ret;
			WRITE_ONCE(w->done_gen, gen);
			wake_up(&w->wq);
			continue;
		}
		if (gen != w->done_gen) {
			w->req_err = 0;
			WRITE_ONCE(w->done_gen, gen);
			wake_up(&w->wq);
		}
		if (!w->running) {
			wait_event_interruptible(w->wq, kthread_should_stop() ||
						 READ_ONCE(w->req_gen) != w->done_gen);
			continue;
		}
		if (ktime_after(ktime_get(), READ_ONCE(w->deadline))) {
			if (!w->expired) {
				w->expired = true;
				w->in_sync = false;
				dev_emerg(&w->client->dev,
					  "user space heartbeat missed, PMIC watchdog reset follows\n");
			}
			wait_event_interruptible_timeout(w->wq, kthread_should_stop() ||
							 READ_ONCE(w->req_gen) != w->done_gen,
							 msecs_to_jiffies(50));
			continue;
		}
		if (w->expired) {
			w->expired = false;
			dev_warn(&w->client->dev, "heartbeat back before reset, resynchronising\n");
		}
		ret = w->in_sync ? tps_qa_sequence(w) : -EAGAIN;
		if (ret) {
			w->resyncs++;
			w->in_sync = false;
			if (ret != -EAGAIN)
				dev_warn_ratelimited(&w->client->dev, "sequence error %d, resync\n", ret);
			if (tps_qa_flush(w))
				msleep(20);
		}
	}
	return 0;
}

static int tps_qa_request(struct tps_qa_wdt *w, bool run)
{
	unsigned long gen;
	long left;
	int ret;

	mutex_lock(&w->req_lock);
	WRITE_ONCE(w->want_run, run);
	gen = READ_ONCE(w->req_gen) + 1;
	WRITE_ONCE(w->req_gen, gen);
	wake_up(&w->wq);
	left = wait_event_timeout(w->wq, READ_ONCE(w->done_gen) == gen,
				  msecs_to_jiffies(REQ_TIMEOUT_MS));
	ret = left ? w->req_err : -ETIMEDOUT;
	if (!ret && w->running != run)
		ret = -EIO;
	mutex_unlock(&w->req_lock);
	return ret;
}

static void tps_qa_touch(struct tps_qa_wdt *w)
{
	WRITE_ONCE(w->deadline, ktime_add_ms(ktime_get(), w->wdd.timeout * MSEC_PER_SEC));
}

static int tps_qa_wdt_start(struct watchdog_device *wdd)
{
	struct tps_qa_wdt *w = watchdog_get_drvdata(wdd);

	tps_qa_touch(w);
	return tps_qa_request(w, true);
}

static int tps_qa_wdt_stop(struct watchdog_device *wdd)
{
	return tps_qa_request(watchdog_get_drvdata(wdd), false);
}

static int tps_qa_wdt_ping(struct watchdog_device *wdd)
{
	tps_qa_touch(watchdog_get_drvdata(wdd));
	return 0;
}

static int tps_qa_wdt_set_timeout(struct watchdog_device *wdd, unsigned int t)
{
	wdd->timeout = t;
	tps_qa_touch(watchdog_get_drvdata(wdd));
	return 0;
}

static unsigned int tps_qa_wdt_get_timeleft(struct watchdog_device *wdd)
{
	struct tps_qa_wdt *w = watchdog_get_drvdata(wdd);
	s64 ms = ktime_ms_delta(READ_ONCE(w->deadline), ktime_get());

	return ms > 0 ? DIV_ROUND_UP(ms, MSEC_PER_SEC) : 0;
}

static const struct watchdog_info tps_qa_wdt_info = {
	.identity = "TPS6594 Q&A PMIC watchdog",
	.options = WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE |
		   WDIOF_CARDRESET,
};

static const struct watchdog_ops tps_qa_wdt_ops = {
	.owner = THIS_MODULE,
	.start = tps_qa_wdt_start,
	.stop = tps_qa_wdt_stop,
	.ping = tps_qa_wdt_ping,
	.set_timeout = tps_qa_wdt_set_timeout,
	.get_timeleft = tps_qa_wdt_get_timeleft,
};

static int tps_qa_pm_pause(struct tps_qa_wdt *w)
{
	int ret;

	if (!READ_ONCE(w->want_run))
		return 0;
	ret = tps_qa_request(w, false);
	if (ret) {
		dev_err(&w->client->dev, "cannot pause PMIC watchdog, abort suspend: %d\n", ret);
		return ret;
	}
	w->pm_paused = true;
	return 0;
}

static void tps_qa_pm_restart(struct tps_qa_wdt *w)
{
	int ret;

	if (!w->pm_paused)
		return;
	w->pm_paused = false;
	tps_qa_touch(w);
	ret = tps_qa_request(w, true);
	if (ret)
		dev_err(&w->client->dev, "failed to restart PMIC watchdog after resume: %d\n", ret);
}

static int tps_qa_pm_notify(struct notifier_block *nb, unsigned long action, void *unused)
{
	struct tps_qa_wdt *w = container_of(nb, struct tps_qa_wdt, pm_nb);

	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		return notifier_from_errno(tps_qa_pm_pause(w));
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		tps_qa_pm_restart(w);
		break;
	}
	return NOTIFY_DONE;
}

static int tps_qa_suspend(struct device *dev)
{
	return resume_early ? tps_qa_pm_pause(dev_get_drvdata(dev)) : 0;
}

static int tps_qa_resume(struct device *dev)
{
	if (resume_early)
		tps_qa_pm_restart(dev_get_drvdata(dev));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tps_qa_pm_ops, tps_qa_suspend, tps_qa_resume);

static int tps_qa_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tps_qa_wdt *w;
	int mode, thr, fail, err, ret;

	w = devm_kzalloc(dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	w->client = client;
	mutex_init(&w->req_lock);
	init_waitqueue_head(&w->wq);
	i2c_set_clientdata(client, w);

	mode = tps_read(w, WD_MODE);
	thr = tps_read(w, WD_THR);
	fail = tps_read(w, WD_FAIL);
	err = tps_read(w, WD_ERR);
	if (mode < 0 || thr < 0 || fail < 0 || err < 0)
		return dev_err_probe(dev, -ENODEV, "PMIC watchdog registers not readable\n");
	dev_info(dev, "MODE=0x%02x THR=0x%02x FAIL=0x%02x ERR=0x%02x\n", mode, thr, fail, err);

	if (err & (ERR_RST_INT | ERR_LW_TIMEOUT)) {
		w->wdd.bootstatus = WDIOF_CARDRESET;
		dev_warn(dev, "previous reset was caused by the PMIC watchdog (ERR=0x%02x)\n", err);
	}
	if (err)
		tps_write(w, WD_ERR, err);

	if (fail & (FAIL_FIRST_OK | FAIL_CNT_MASK)) {
		/* Left running by an earlier instance: answer, then hold it. */
		w->running = true;
		w->in_sync = false;
		tps_qa_flush(w);
		ret = tps_qa_pause_hw(w);
		w->running = false;
	} else {
		ret = tps_qa_hold(w);
	}
	if (ret)
		return dev_err_probe(dev, ret, "cannot hold PMIC watchdog in Long Window\n");

	w->wdd.info = &tps_qa_wdt_info;
	w->wdd.ops = &tps_qa_wdt_ops;
	w->wdd.parent = dev;
	w->wdd.min_timeout = 1;
	w->wdd.max_timeout = 3600;
	w->wdd.timeout = DEFAULT_TIMEOUT;
	watchdog_init_timeout(&w->wdd, timeout, dev);
	watchdog_set_nowayout(&w->wdd, nowayout);
	watchdog_set_drvdata(&w->wdd, w);
	tps_qa_touch(w);

	w->task = kthread_run(tps_qa_thread, w, "tps6594-qa-wdt");
	if (IS_ERR(w->task))
		return PTR_ERR(w->task);

	ret = watchdog_register_device(&w->wdd);
	if (ret) {
		kthread_stop(w->task);
		return ret;
	}
	w->pm_nb.notifier_call = tps_qa_pm_notify;
	if (!resume_early)
		register_pm_notifier(&w->pm_nb);
	dev_info(dev, "registered watchdog%d, %s resume\n", w->wdd.id,
		 resume_early ? "early" : "post-thaw");
	return 0;
}

static void tps_qa_remove(struct i2c_client *client)
{
	struct tps_qa_wdt *w = i2c_get_clientdata(client);

	if (!resume_early)
		unregister_pm_notifier(&w->pm_nb);
	watchdog_unregister_device(&w->wdd);
	if (w->running)
		tps_qa_request(w, false);
	kthread_stop(w->task);
}

/* A SoC reboot does not reset the PMIC: hold the watchdog across it. */
static void tps_qa_shutdown(struct i2c_client *client)
{
	struct tps_qa_wdt *w = i2c_get_clientdata(client);

	if (w->running)
		tps_qa_request(w, false);
}

static const struct of_device_id tps_qa_of_match[] = {
	{ .compatible = "ti,tps6594-qa-wdt" },
	{ }
};
MODULE_DEVICE_TABLE(of, tps_qa_of_match);

static struct i2c_driver tps_qa_driver = {
	.driver = {
		.name = "tps6594-qa-wdt",
		.of_match_table = tps_qa_of_match,
		.pm = pm_sleep_ptr(&tps_qa_pm_ops),
	},
	.probe = tps_qa_probe,
	.remove = tps_qa_remove,
	.shutdown = tps_qa_shutdown,
};
module_i2c_driver(tps_qa_driver);

MODULE_DESCRIPTION("TPS6594 Q&A watchdog on the PMIC I2C2 interface");
MODULE_LICENSE("GPL");
