/*
 * rt_timer_core.c - 内核态高精度定时器模块
 *
 * 提供基于 hrtimer 的高精度周期/单次定时功能，
 * 通过 miscdevice 向用户态暴露 IOCTL 接口。
 *
 * 关键设计：
 *   - 使用数组管理固定数量 (MAX_TIMERS) 的定时器，位图分配空闲槽位
 *   - 每个 open fd 拥有独立的事件环形缓冲区
 *   - 支持 blocking read、poll、SIGIO 异步通知
 *   - hrtimer 回调中处理 overrun 检测，递增 miss_count
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/bitops.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/device.h>

#include "../include/rt_timer_ioctl.h"

/* ======================== 常量定义 ======================== */

#define MAX_TIMERS              256
#define EVENT_RING_SIZE         64
#define RT_TIMER_DRV_NAME       "rt_timer_core"

/* ======================== 数据结构 ======================== */

/**
 * struct rt_timer - 内核定时器对象
 * @timer_id:    定时器 ID (数组索引)
 * @state:       当前状态 (RT_TIMER_STATE_*)
 * @mode:        模式 (单次/周期)
 * @clock_type:  时钟类型
 * @interval_ns: 间隔纳秒数
 * @hrt:         内核高精度定时器
 * @sequence:    触发计数
 * @miss_count:  丢失的触发次数 (overrun)
 * @last_expires: 上次设置的到期时间
 * @lock:        保护本定时器结构的自旋锁
 * @in_use:      该槽位是否被使用
 */

/* 前向声明，因为 struct rt_timer 中引用了该类型 */
struct rt_timer_file_info;

struct rt_timer {
	int             timer_id;
	uint32_t        state;
	uint32_t        mode;
	uint32_t        clock_type;
	uint64_t        interval_ns;
	struct hrtimer  hrt;
	uint64_t        sequence;
	uint64_t        miss_count;
	ktime_t         last_expires;
	spinlock_t      lock;
	bool            in_use;
	/* 指向创建此定时器的 file_info，用于回调中投递事件 */
	struct rt_timer_file_info *owner_file;
};

/**
 * struct rt_timer_file_info - per-file 数据结构
 * @timers:         关联的定时器 ID 列表 (位图标记)
 * @ring:           事件环形缓冲区
 * @ring_head:      环形缓冲区头指针 (写入位置)
 * @ring_tail:      环形缓冲区尾指针 (读取位置)
 * @ring_count:     缓冲区中有效事件数
 * @read_wait:      等待队列 (用于阻塞 read / poll)
 * @fasync:         fasync 异步通知结构
 * @ring_lock:      保护环形缓冲区的自旋锁
 */
struct rt_timer_file_info {
	unsigned long            timers[BITS_TO_LONGS(MAX_TIMERS)];
	struct rt_timer_event    ring[EVENT_RING_SIZE];
	int                      ring_head;
	int                      ring_tail;
	int                      ring_count;
	wait_queue_head_t        read_wait;
	struct fasync_struct    *fasync;
	spinlock_t               ring_lock;
};

/* ======================== 全局变量 ======================== */

static struct rt_timer        g_timers[MAX_TIMERS];
static unsigned long          g_timer_bitmap[BITS_TO_LONGS(MAX_TIMERS)];
static spinlock_t             g_timers_lock;  /* 保护定时器数组和位图 */

static struct miscdevice      g_miscdev;

/* ======================== 辅助函数 ======================== */

/**
 * timer_id_to_clock_base - 根据 clock_type 获取对应的 clock_base
 */
static clockid_t timer_id_to_clock_base(uint32_t clock_type)
{
	switch (clock_type) {
	case RT_CLOCK_MONOTONIC:
		return CLOCK_MONOTONIC;
	case RT_CLOCK_REALTIME:
		return CLOCK_REALTIME;
	case RT_CLOCK_BOOTTIME:
		return CLOCK_BOOTTIME;
	default:
		return CLOCK_MONOTONIC;
	}
}

/**
 * ktime_get_by_clock - 根据 clock_type 获取当前时间
 */
static ktime_t ktime_get_by_clock(uint32_t clock_type)
{
	switch (clock_type) {
	case RT_CLOCK_MONOTONIC:
		return ktime_get();
	case RT_CLOCK_REALTIME:
		return ktime_get_real();
	case RT_CLOCK_BOOTTIME:
		return ktime_get_boottime();
	default:
		return ktime_get();
	}
}

/* ======================== 事件环形缓冲区操作 ======================== */

/**
 * ring_push_event - 向 per-file 的环形缓冲区推入一个事件
 * @info:   per-file 数据结构
 * @event:  事件内容
 *
 * 如果缓冲区已满，丢弃新事件并返回 -ENOSPC。
 * 调用前需持有 ring_lock。
 */
static int ring_push_event_locked(struct rt_timer_file_info *info,
				  const struct rt_timer_event *event)
{
	if (info->ring_count >= EVENT_RING_SIZE)
		return -ENOSPC;

	info->ring[info->ring_head] = *event;
	info->ring_head = (info->ring_head + 1) % EVENT_RING_SIZE;
	info->ring_count++;
	return 0;
}

/**
 * ring_pop_event - 从环形缓冲区取出一个事件
 * @info:   per-file 数据结构
 * @event:  输出事件内容
 *
 * 如果缓冲区为空，返回 -EAGAIN。
 * 调用前需持有 ring_lock。
 */
static int ring_pop_event_locked(struct rt_timer_file_info *info,
				 struct rt_timer_event *event)
{
	if (info->ring_count <= 0)
		return -EAGAIN;

	*event = info->ring[info->ring_tail];
	info->ring_tail = (info->ring_tail + 1) % EVENT_RING_SIZE;
	info->ring_count--;
	return 0;
}

/* ======================== hrtimer 回调 ======================== */

/**
 * rt_timer_hrtimer_callback - hrtimer 到期回调函数
 *
 * 返回值：
 *   - HRTIMER_RESTART: 需要重启定时器 (周期模式)
 *   - HRTIMER_NORESTART: 无需重启 (单次模式或已停止)
 */
static enum hrtimer_restart rt_timer_hrtimer_callback(struct hrtimer *hrt)
{
	struct rt_timer *timer = container_of(hrt, struct rt_timer, hrt);
	struct rt_timer_event event;
	ktime_t now;
	unsigned long flags;
	uint64_t overrun;

	spin_lock_irqsave(&timer->lock, flags);

	/* 如果定时器已被停止或释放，不再重启 */
	if (timer->state != RT_TIMER_STATE_RUNNING) {
		spin_unlock_irqrestore(&timer->lock, flags);
		return HRTIMER_NORESTART;
	}

	/* 获取当前时间作为触发时间戳 */
	now = ktime_get_by_clock(timer->clock_type);

	/* 递增触发序列 */
	timer->sequence++;

	/* 计算 overrun：对于周期定时器，检查实际经过时间 */
	if (timer->mode == RT_TIMER_MODE_PERIODIC && timer->interval_ns > 0) {
		ktime_t delta = ktime_sub(now, timer->last_expires);
		uint64_t delta_ns = ktime_to_ns(delta);

		/* 如果实际间隔超过 interval_ns 的 1.5 倍，认为发生了 overrun */
		if (delta_ns > timer->interval_ns + (timer->interval_ns >> 1)) {
			overrun = delta_ns / timer->interval_ns;
			if (overrun > 1)
				timer->miss_count += (overrun - 1);
		}
	}

	/* 更新 last_expires */
	timer->last_expires = now;

	/* 准备事件通知数据 */
	event.timer_id = timer->timer_id;
	event.trigger_time_ns = ktime_to_ns(now);
	event.sequence = timer->sequence;

	spin_unlock_irqrestore(&timer->lock, flags);

	/*
	 * 通过 timer->owner_file 将事件投递到创建该定时器的 fd
	 * 的环形缓冲区中，同时唤醒等待队列和触发 SIGIO 异步通知。
	 */
	{
		struct rt_timer_file_info *info;
		unsigned long fflags;

		spin_lock_irqsave(&timer->lock, flags);
		info = timer->owner_file;
		spin_unlock_irqrestore(&timer->lock, flags);

		if (info) {
			spin_lock_irqsave(&info->ring_lock, fflags);
			ring_push_event_locked(info, &event);
			spin_unlock_irqrestore(&info->ring_lock, fflags);

			/* 唤醒等待队列 */
			wake_up_interruptible(&info->read_wait);

			/* 发送 SIGIO 异步通知 */
			if (info->fasync)
				kill_fasync(&info->fasync, SIGIO, POLL_IN);
		}
	}

	/* 重启或停止 */
	if (timer->mode == RT_TIMER_MODE_PERIODIC) {
		ktime_t now2 = ktime_get_by_clock(timer->clock_type);
		ktime_t interval = ns_to_ktime(timer->interval_ns);

		hrtimer_forward(hrt, now2, interval);
		return HRTIMER_RESTART;
	}

	return HRTIMER_NORESTART;
}

/* ======================== 定时器管理 ======================== */

/**
 * alloc_timer_id - 分配一个空闲的定时器 ID
 * 持有 g_timers_lock 时调用
 */
static int alloc_timer_id_locked(void)
{
	int id;

	id = find_first_zero_bit(g_timer_bitmap, MAX_TIMERS);
	if (id >= MAX_TIMERS)
		return -ENOSPC;

	__set_bit(id, g_timer_bitmap);
	g_timers[id].in_use = true;
	g_timers[id].timer_id = id;
	return id;
}

/**
 * free_timer_id - 释放定时器 ID
 * 持有 g_timers_lock 时调用
 */
static void free_timer_id_locked(int id)
{
	if (id < 0 || id >= MAX_TIMERS)
		return;
	if (!g_timers[id].in_use)
		return;

	g_timers[id].in_use = false;
	__clear_bit(id, g_timer_bitmap);
}

/**
 * find_timer - 根据 timer_id 查找定时器，并检查是否属于指定 file_info
 */
static struct rt_timer *find_timer(int timer_id,
				   struct rt_timer_file_info *info)
{
	struct rt_timer *timer;
	unsigned long flags;

	if (timer_id < 0 || timer_id >= MAX_TIMERS)
		return NULL;

	timer = &g_timers[timer_id];

	spin_lock_irqsave(&g_timers_lock, flags);
	if (!timer->in_use) {
		spin_unlock_irqrestore(&g_timers_lock, flags);
		return NULL;
	}

	/* 检查是否属于当前 file_info */
	if (info && !test_bit(timer_id, info->timers)) {
		spin_unlock_irqrestore(&g_timers_lock, flags);
		return NULL;
	}
	spin_unlock_irqrestore(&g_timers_lock, flags);

	return timer;
}

/* ======================== IOCTL 实现 ======================== */

static long rt_timer_ioctl_create(struct file *file,
				  unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	struct rt_timer_create_params params;
	struct rt_timer *timer;
	unsigned long flags;
	int id;

	if (copy_from_user(&params, (void __user *)arg, sizeof(params)))
		return -EFAULT;

	/* 验证参数 */
	if (params.interval_ns == 0)
		return -EINVAL;
	if (params.mode != RT_TIMER_MODE_ONESHOT &&
	    params.mode != RT_TIMER_MODE_PERIODIC)
		return -EINVAL;
	if (params.clock_type > RT_CLOCK_BOOTTIME)
		return -EINVAL;

	/* 分配定时器 ID */
	spin_lock_irqsave(&g_timers_lock, flags);
	id = alloc_timer_id_locked();
	if (id < 0) {
		spin_unlock_irqrestore(&g_timers_lock, flags);
		return id;
	}
	timer = &g_timers[id];

	/* 初始化定时器结构体 */
	timer->state       = RT_TIMER_STATE_STOPPED;
	timer->mode        = params.mode;
	timer->clock_type  = params.clock_type;
	timer->interval_ns = params.interval_ns;
	timer->sequence    = 0;
	timer->miss_count  = 0;
	timer->last_expires = 0;
	timer->owner_file  = info;
	spin_lock_init(&timer->lock);

	/* 记录该定时器属于当前 fd */
	__set_bit(id, info->timers);

	spin_unlock_irqrestore(&g_timers_lock, flags);

	/* 初始化 hrtimer（必须在释放全局锁后，因为回调中可能获取全局锁） */
	hrtimer_init(&timer->hrt,
		     timer_id_to_clock_base(timer->clock_type),
		     HRTIMER_MODE_REL);

	timer->hrt.function = rt_timer_hrtimer_callback;

	/* 返回 timer_id 给用户态 */
	params.timer_id = id;
	if (copy_to_user((void __user *)arg, &params, sizeof(params))) {
		/* 如果 copy_to_user 失败，回滚 */
		hrtimer_cancel(&timer->hrt);
		spin_lock_irqsave(&g_timers_lock, flags);
		__clear_bit(id, info->timers);
		free_timer_id_locked(id);
		spin_unlock_irqrestore(&g_timers_lock, flags);
		return -EFAULT;
	}

	return 0;
}

static long rt_timer_ioctl_start(struct file *file,
				 unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	uint32_t timer_id;
	struct rt_timer *timer;
	unsigned long flags;
	ktime_t now, interval;

	if (copy_from_user(&timer_id, (void __user *)arg, sizeof(timer_id)))
		return -EFAULT;

	timer = find_timer(timer_id, info);
	if (!timer)
		return -ENOENT;

	spin_lock_irqsave(&timer->lock, flags);

	if (timer->state == RT_TIMER_STATE_RUNNING) {
		spin_unlock_irqrestore(&timer->lock, flags);
		return -EALREADY;
	}

	timer->state = RT_TIMER_STATE_RUNNING;
	timer->sequence = 0;
	timer->miss_count = 0;

	now = ktime_get_by_clock(timer->clock_type);
	interval = ns_to_ktime(timer->interval_ns);
	timer->last_expires = now;

	hrtimer_start(&timer->hrt, interval, HRTIMER_MODE_REL);

	spin_unlock_irqrestore(&timer->lock, flags);
	return 0;
}

static long rt_timer_ioctl_stop(struct file *file,
				unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	uint32_t timer_id;
	struct rt_timer *timer;
	unsigned long flags;

	if (copy_from_user(&timer_id, (void __user *)arg, sizeof(timer_id)))
		return -EFAULT;

	timer = find_timer(timer_id, info);
	if (!timer)
		return -ENOENT;

	spin_lock_irqsave(&timer->lock, flags);
	timer->state = RT_TIMER_STATE_STOPPED;
	hrtimer_try_to_cancel(&timer->hrt);
	spin_unlock_irqrestore(&timer->lock, flags);

	return 0;
}

static long rt_timer_ioctl_pause(struct file *file,
				 unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	uint32_t timer_id;
	struct rt_timer *timer;
	unsigned long flags;

	if (copy_from_user(&timer_id, (void __user *)arg, sizeof(timer_id)))
		return -EFAULT;

	timer = find_timer(timer_id, info);
	if (!timer)
		return -ENOENT;

	spin_lock_irqsave(&timer->lock, flags);

	if (timer->state != RT_TIMER_STATE_RUNNING) {
		spin_unlock_irqrestore(&timer->lock, flags);
		return -EINVAL;
	}

	timer->state = RT_TIMER_STATE_PAUSED;
	hrtimer_try_to_cancel(&timer->hrt);

	spin_unlock_irqrestore(&timer->lock, flags);
	return 0;
}

static long rt_timer_ioctl_resume(struct file *file,
				  unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	uint32_t timer_id;
	struct rt_timer *timer;
	unsigned long flags;
	ktime_t interval;

	if (copy_from_user(&timer_id, (void __user *)arg, sizeof(timer_id)))
		return -EFAULT;

	timer = find_timer(timer_id, info);
	if (!timer)
		return -ENOENT;

	spin_lock_irqsave(&timer->lock, flags);

	if (timer->state != RT_TIMER_STATE_PAUSED) {
		spin_unlock_irqrestore(&timer->lock, flags);
		return -EINVAL;
	}

	timer->state = RT_TIMER_STATE_RUNNING;
	interval = ns_to_ktime(timer->interval_ns);
	timer->last_expires = ktime_get_by_clock(timer->clock_type);
	hrtimer_start(&timer->hrt, interval, HRTIMER_MODE_REL);

	spin_unlock_irqrestore(&timer->lock, flags);
	return 0;
}

static long rt_timer_ioctl_set(struct file *file,
			       unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	struct rt_timer_set_params params;
	struct rt_timer *timer;
	unsigned long flags;
	int was_running;

	if (copy_from_user(&params, (void __user *)arg, sizeof(params)))
		return -EFAULT;

	if (params.interval_ns == 0)
		return -EINVAL;
	if (params.mode != RT_TIMER_MODE_ONESHOT &&
	    params.mode != RT_TIMER_MODE_PERIODIC)
		return -EINVAL;

	timer = find_timer(params.timer_id, info);
	if (!timer)
		return -ENOENT;

	spin_lock_irqsave(&timer->lock, flags);

	was_running = (timer->state == RT_TIMER_STATE_RUNNING);

	/* 如果正在运行，先取消旧的 hrtimer */
	if (was_running)
		hrtimer_try_to_cancel(&timer->hrt);

	timer->mode = params.mode;
	timer->interval_ns = params.interval_ns;

	/* 如果之前正在运行，按新间隔重新启动 */
	if (was_running) {
		ktime_t interval = ns_to_ktime(timer->interval_ns);
		timer->last_expires = ktime_get_by_clock(timer->clock_type);
		hrtimer_start(&timer->hrt, interval, HRTIMER_MODE_REL);
	}

	spin_unlock_irqrestore(&timer->lock, flags);
	return 0;
}

static long rt_timer_ioctl_status(struct file *file,
				  unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	struct rt_timer_status status;
	struct rt_timer *timer;
	unsigned long flags;

	if (copy_from_user(&status, (void __user *)arg, sizeof(status)))
		return -EFAULT;

	timer = find_timer(status.timer_id, info);
	if (!timer)
		return -ENOENT;

	spin_lock_irqsave(&timer->lock, flags);
	status.state       = timer->state;
	status.mode        = timer->mode;
	status.interval_ns = timer->interval_ns;
	status.expires_ns  = ktime_to_ns(timer->last_expires);
	status.miss_count  = timer->miss_count;
	spin_unlock_irqrestore(&timer->lock, flags);

	if (copy_to_user((void __user *)arg, &status, sizeof(status)))
		return -EFAULT;

	return 0;
}

static long rt_timer_ioctl_destroy(struct file *file,
				   unsigned long arg)
{
	struct rt_timer_file_info *info = file->private_data;
	uint32_t timer_id;
	struct rt_timer *timer;
	unsigned long flags;

	if (copy_from_user(&timer_id, (void __user *)arg, sizeof(timer_id)))
		return -EFAULT;

	timer = find_timer(timer_id, info);
	if (!timer)
		return -ENOENT;

	hrtimer_cancel(&timer->hrt);

	spin_lock_irqsave(&g_timers_lock, flags);
	timer->state = RT_TIMER_STATE_RELEASED;
	__clear_bit(timer_id, info->timers);
	free_timer_id_locked(timer_id);
	spin_unlock_irqrestore(&g_timers_lock, flags);
	return 0;
}

static long rt_timer_ioctl_max_count(struct file *file,
				     unsigned long arg)
{
	uint32_t max = MAX_TIMERS;

	if (copy_to_user((void __user *)arg, &max, sizeof(max)))
		return -EFAULT;

	return 0;
}

static long rt_timer_ioctl_async(struct file *file,
				 unsigned long arg)
{
	/*
	 * 异步通知使能/禁用的实际工作在 fasync 中处理。
	 * 这个 ioctl 只是一个触发点，让用户态可以显式调用。
	 * fasync 的 enable/disable 由 fcntl(F_SETFL, FASYNC) 控制。
	 */
	return 0;
}

static long rt_timer_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	switch (cmd) {
	case RT_TIMER_IOC_CREATE:
		return rt_timer_ioctl_create(file, arg);
	case RT_TIMER_IOC_START:
		return rt_timer_ioctl_start(file, arg);
	case RT_TIMER_IOC_STOP:
		return rt_timer_ioctl_stop(file, arg);
	case RT_TIMER_IOC_PAUSE:
		return rt_timer_ioctl_pause(file, arg);
	case RT_TIMER_IOC_RESUME:
		return rt_timer_ioctl_resume(file, arg);
	case RT_TIMER_IOC_SET:
		return rt_timer_ioctl_set(file, arg);
	case RT_TIMER_IOC_STATUS:
		return rt_timer_ioctl_status(file, arg);
	case RT_TIMER_IOC_DESTROY:
		return rt_timer_ioctl_destroy(file, arg);
	case RT_TIMER_IOC_MAX_COUNT:
		return rt_timer_ioctl_max_count(file, arg);
	case RT_TIMER_IOC_ASYNC:
		return rt_timer_ioctl_async(file, arg);
	default:
		return -ENOTTY;
	}
}

/* ======================== 文件操作接口 ======================== */

static int rt_timer_open(struct inode *inode, struct file *file)
{
	struct rt_timer_file_info *info;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	bitmap_zero(info->timers, MAX_TIMERS);
	info->ring_head = 0;
	info->ring_tail = 0;
	info->ring_count = 0;
	info->fasync = NULL;
	spin_lock_init(&info->ring_lock);
	init_waitqueue_head(&info->read_wait);

	file->private_data = info;
	return 0;
}

static int rt_timer_release(struct inode *inode, struct file *file)
{
	struct rt_timer_file_info *info = file->private_data;
	struct rt_timer *timer;
	unsigned long flags;
	int id;

	if (!info)
		return 0;

	/* 先取消所有定时器（不能在持有锁时调用 hrtimer_cancel） */
	for_each_set_bit(id, info->timers, MAX_TIMERS) {
		timer = &g_timers[id];
		hrtimer_cancel(&timer->hrt);
	}

	/* 再清理状态和位图 */
	spin_lock_irqsave(&g_timers_lock, flags);

	for_each_set_bit(id, info->timers, MAX_TIMERS) {
		timer = &g_timers[id];
		timer->state = RT_TIMER_STATE_RELEASED;
		timer->owner_file = NULL;
		free_timer_id_locked(id);
	}

	spin_unlock_irqrestore(&g_timers_lock, flags);

	/* 清理 fasync */
	if (info->fasync)
		fasync_helper(-1, file, 0, &info->fasync);

	kfree(info);
	file->private_data = NULL;
	return 0;
}

static ssize_t rt_timer_read(struct file *file, char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct rt_timer_file_info *info = file->private_data;
	struct rt_timer_event event;
	unsigned long flags;
	ssize_t ret;
	int err;

	if (!info)
		return -EBADF;

	/* 每次读取必须能容纳至少一个事件 */
	if (count < sizeof(struct rt_timer_event))
		return -EINVAL;

	/* 非阻塞模式下，缓冲区为空则直接返回 */
	if (file->f_flags & O_NONBLOCK) {
		spin_lock_irqsave(&info->ring_lock, flags);
		err = ring_pop_event_locked(info, &event);
		spin_unlock_irqrestore(&info->ring_lock, flags);

		if (err < 0)
			return -EAGAIN;

		if (copy_to_user(buf, &event, sizeof(event)))
			return -EFAULT;
		return sizeof(event);
	}

	/* 阻塞模式：等待事件可用 */
	for (;;) {
		spin_lock_irqsave(&info->ring_lock, flags);
		err = ring_pop_event_locked(info, &event);
		spin_unlock_irqrestore(&info->ring_lock, flags);

		if (err == 0)
			break;

		/* 检查是否有信号待处理 */
		if (signal_pending(current))
			return -ERESTARTSYS;

		/* 等待事件 */
		err = wait_event_interruptible(info->read_wait,
					       info->ring_count > 0);
		if (err < 0)
			return err;
	}

	if (copy_to_user(buf, &event, sizeof(event)))
		return -EFAULT;

	ret = sizeof(event);
	return ret;
}

static unsigned int rt_timer_poll(struct file *file,
				  struct poll_table_struct *wait)
{
	struct rt_timer_file_info *info = file->private_data;
	unsigned int mask = 0;

	if (!info)
		return POLLERR;

	poll_wait(file, &info->read_wait, wait);

	if (info->ring_count > 0)
		mask |= POLLIN | POLLRDNORM;

	return mask;
}

static int rt_timer_fasync(int fd, struct file *file, int mode)
{
	struct rt_timer_file_info *info = file->private_data;

	if (!info)
		return -EBADF;

	return fasync_helper(fd, file, mode, &info->fasync);
}

/* ======================== file_operations 结构 ======================== */

static const struct file_operations rt_timer_fops = {
	.owner          = THIS_MODULE,
	.open           = rt_timer_open,
	.release        = rt_timer_release,
	.unlocked_ioctl = rt_timer_ioctl,
	.read           = rt_timer_read,
	.poll           = rt_timer_poll,
	.fasync         = rt_timer_fasync,
};

/* ======================== 模块初始化/退出 ======================== */

static int __init rt_timer_module_init(void)
{
	int ret;
	int i;

	/* 初始化全局锁 */
	spin_lock_init(&g_timers_lock);

	/* 初始化定时器数组和位图 */
	bitmap_zero(g_timer_bitmap, MAX_TIMERS);
	for (i = 0; i < MAX_TIMERS; i++) {
		g_timers[i].in_use = false;
		g_timers[i].owner_file = NULL;
		spin_lock_init(&g_timers[i].lock);
	}

	/* 设置 miscdevice */
	g_miscdev.minor = MISC_DYNAMIC_MINOR;
	g_miscdev.name  = RT_TIMER_DEV_NAME;
	g_miscdev.fops  = &rt_timer_fops;
	g_miscdev.mode  = 0666;

	ret = misc_register(&g_miscdev);
	if (ret) {
		pr_err("rt_timer: failed to register miscdevice, err=%d\n", ret);
		return ret;
	}

	pr_info("rt_timer: module loaded, device /dev/%s registered\n",
		RT_TIMER_DEV_NAME);
	return 0;
}

static void __exit rt_timer_module_exit(void)
{
	int i;
	unsigned long flags;

	/* 先取消所有定时器（不能在持有锁时调用 hrtimer_cancel，可能睡眠） */
	for (i = 0; i < MAX_TIMERS; i++) {
		if (g_timers[i].in_use)
			hrtimer_cancel(&g_timers[i].hrt);
	}

	/* 再清理状态 */
	spin_lock_irqsave(&g_timers_lock, flags);
	for (i = 0; i < MAX_TIMERS; i++) {
		if (g_timers[i].in_use) {
			g_timers[i].state = RT_TIMER_STATE_RELEASED;
			g_timers[i].in_use = false;
		}
	}
	bitmap_zero(g_timer_bitmap, MAX_TIMERS);
	spin_unlock_irqrestore(&g_timers_lock, flags);

	misc_deregister(&g_miscdev);
	pr_info("rt_timer: module unloaded\n");
}

module_init(rt_timer_module_init);
module_exit(rt_timer_module_exit);

MODULE_LICENSE("GPL v2");  /* MIT compatible */
MODULE_AUTHOR("Real-Time Timer Framework Team");
MODULE_DESCRIPTION("High-resolution timer kernel module with event notification");
MODULE_VERSION("1.0");