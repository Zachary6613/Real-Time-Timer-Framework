/*
 * rt_timer_lib.c - 用户态定时器静态库
 *
 * 封装内核 IOCTL 接口，提供两种调度模式：
 *   - MULTI:  每个定时器独立对应一个内核 hrtimer，精度最高
 *   - MERGED: 所有定时器合并为一个内核 hrtimer (GCD 频率)，
 *              用户态计数分频触发各回调，CPU 占用更低
 *
 * 对外暴露统一的 rt_timer_* API，模式在 init 时选择。
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>

#include "../include/rt_timer.h"

/* ======================== 内部数据结构 ======================== */

struct rt_timer_handle {
    uint32_t            timer_id;      /* 在 MULTI 模式下为内核 timer_id; MERGED 模式下为内部索引 */
    rt_timer_callback_t callback;
    void               *user_data;
    enum rt_timer_mode  mode;
    uint64_t            interval_ns;
    enum rt_clock_type  clock_type;
    int                 state;
    int                 valid;
};

/* MERGED 模式下每个句柄关联的分频信息 */
struct merged_slot {
    struct rt_timer_handle *handle;
    uint64_t                tick_count;   /* 当前 tick 计数 */
    uint64_t                trigger_at;   /* 触发阈值 (interval_ns / gcd_ns) */
};

#define MAX_MANAGED_HANDLES 256

/* 全局管理器 */
static struct {
    int          fd;
    volatile int running;
    pthread_t    thread;
    int          init_count;

    /* 调度模式 */
    enum rt_timer_sched_mode sched_mode;
    enum rt_clock_type       clock_type;
    int                      cpu_affinity;       /* -1 = 不绑定 */

    /* MULTI 模式: timer_id -> handle 映射 */
    struct rt_timer_handle *multi_handles[MAX_MANAGED_HANDLES];

    /* MERGED 模式: 合并后的内核定时器 ID + 分频槽位 */
    uint32_t             merged_kernel_id;
    int                  merged_slot_count;
    struct merged_slot    merged_slots[MAX_MANAGED_HANDLES];
    uint64_t             merged_gcd_ns;          /* 当前所有定时器的 gcd */
    uint64_t             merged_tick;            /* 全局 tick 计数 */

    pthread_mutex_t      handles_lock;
} g_manager = {
    .fd            = -1,
    .running       = 0,
    .init_count    = 0,
    .sched_mode    = RT_TIMER_SCHED_MULTI,
    .clock_type    = RT_CLOCK_MONOTONIC,
    .cpu_affinity  = -1,
    .multi_handles = {NULL},
    .merged_kernel_id = 0,
    .merged_slot_count = 0,
    .merged_gcd_ns    = 0,
    .merged_tick      = 0,
    .handles_lock     = PTHREAD_MUTEX_INITIALIZER,
};

/* ======================== 内部辅助 ======================== */

static int dev_ioctl(int fd, int cmd, void *arg)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return ioctl(fd, cmd, arg);
}

/* 计算最大公约数 (uint64_t) */
static uint64_t gcd64(uint64_t a, uint64_t b)
{
    while (b) {
        uint64_t t = b;
        b = a % b;
        a = t;
    }
    return a;
}

/* 计算一系列值的最小公倍数 (LCM) — 暂时不用，用 GCD */
static uint64_t gcd_array(const uint64_t *vals, int n)
{
    if (n <= 0) return 0;
    uint64_t g = vals[0];
    for (int i = 1; i < n; i++)
        g = gcd64(g, vals[i]);
    return g;
}

/* ======================== MERGED 模式内部函数 ======================== */

/* 重新计算 merged_gcd_ns 并重建内核定时器 */
static int merged_recalc_and_restart(void)
{
    int count = 0;
    uint64_t intervals[MAX_MANAGED_HANDLES];

    pthread_mutex_lock(&g_manager.handles_lock);

    for (int i = 0; i < g_manager.merged_slot_count; i++) {
        struct rt_timer_handle *h = g_manager.merged_slots[i].handle;
        if (h && h->valid && h->state == RT_TIMER_STATE_RUNNING)
            intervals[count++] = h->interval_ns;
    }

    if (count == 0) {
        /* 没有运行中的定时器，停止内核定时器 */
        if (g_manager.merged_kernel_id > 0)
            dev_ioctl(g_manager.fd, RT_TIMER_IOC_STOP, &g_manager.merged_kernel_id);
        pthread_mutex_unlock(&g_manager.handles_lock);
        return 0;
    }

    uint64_t new_gcd = gcd_array(intervals, count);

    /* 更新各槽位的触发阈值 */
    for (int i = 0; i < g_manager.merged_slot_count; i++) {
        struct rt_timer_handle *h = g_manager.merged_slots[i].handle;
        if (h && h->valid && h->state == RT_TIMER_STATE_RUNNING)
            g_manager.merged_slots[i].trigger_at = h->interval_ns / new_gcd;
    }

    /* 如果 gcd 没变且内核定时器已在跑，不需要重建 */
    if (new_gcd == g_manager.merged_gcd_ns) {
        pthread_mutex_unlock(&g_manager.handles_lock);
        return 0;
    }

    g_manager.merged_gcd_ns = new_gcd;

    /* 停止旧内核定时器 */
    if (g_manager.merged_kernel_id > 0)
        dev_ioctl(g_manager.fd, RT_TIMER_IOC_STOP, &g_manager.merged_kernel_id);

    /* 重建内核定时器 */
    struct rt_timer_create_params cp;
    memset(&cp, 0, sizeof(cp));
    cp.mode        = RT_TIMER_MODE_PERIODIC;
    cp.clock_type  = g_manager.clock_type;
    cp.interval_ns = new_gcd;

    int ret = dev_ioctl(g_manager.fd, RT_TIMER_IOC_CREATE, &cp);
    if (ret == 0) {
        g_manager.merged_kernel_id = cp.timer_id;
        g_manager.merged_tick = 0;
        dev_ioctl(g_manager.fd, RT_TIMER_IOC_START, &g_manager.merged_kernel_id);
    }

    pthread_mutex_unlock(&g_manager.handles_lock);
    return ret;
}

/* merged 模式添加一个句柄 */
static int merged_add_handle(struct rt_timer_handle *h)
{
    pthread_mutex_lock(&g_manager.handles_lock);

    if (g_manager.merged_slot_count >= MAX_MANAGED_HANDLES) {
        pthread_mutex_unlock(&g_manager.handles_lock);
        return -ENOSPC;
    }

    int idx = g_manager.merged_slot_count;
    g_manager.merged_slots[idx].handle     = h;
    g_manager.merged_slots[idx].tick_count = 0;
    g_manager.merged_slots[idx].trigger_at = 0;
    h->timer_id = idx;  /* 在 merged 模式下，timer_id = 内部槽位索引 */
    g_manager.merged_slot_count++;

    pthread_mutex_unlock(&g_manager.handles_lock);
    return 0;
}

/* merged 模式移除一个句柄 */
static void merged_remove_handle(struct rt_timer_handle *h)
{
    pthread_mutex_lock(&g_manager.handles_lock);

    int idx = (int)h->timer_id;
    if (idx >= 0 && idx < g_manager.merged_slot_count) {
        g_manager.merged_slots[idx].handle = NULL;
        /* 不压缩数组，标记为 NULL 即可 */
    }

    pthread_mutex_unlock(&g_manager.handles_lock);
}

/* merged 模式事件分发 */
static void merged_dispatch(uint64_t now_ns, uint64_t seq)
{
    pthread_mutex_lock(&g_manager.handles_lock);

    g_manager.merged_tick++;

    for (int i = 0; i < g_manager.merged_slot_count; i++) {
        struct merged_slot *slot = &g_manager.merged_slots[i];
        struct rt_timer_handle *h = slot->handle;
        if (!h || !h->valid || h->state != RT_TIMER_STATE_RUNNING)
            continue;

        slot->tick_count++;
        if (slot->tick_count >= slot->trigger_at) {
            slot->tick_count = 0;

            if (h->mode == RT_TIMER_MODE_ONESHOT)
                h->state = RT_TIMER_STATE_STOPPED;

            if (h->callback) {
                rt_timer_callback_t cb = h->callback;
                uint32_t tid = h->timer_id;
                void *ud = h->user_data;
                uint64_t t_ns = now_ns;
                pthread_mutex_unlock(&g_manager.handles_lock);
                cb(tid, t_ns, seq, ud);
                pthread_mutex_lock(&g_manager.handles_lock);
            }
        }
    }

    pthread_mutex_unlock(&g_manager.handles_lock);
}

/* ======================== 核心 API 实现 ======================== */

int rt_timer_init(const rt_timer_init_attr_t *attr)
{
    if (g_manager.init_count > 0) {
        g_manager.init_count++;
        return 0;
    }

    /* 应用配置 */
    if (attr) {
        g_manager.sched_mode = attr->sched_mode;
        g_manager.clock_type = attr->clock_type;
        g_manager.cpu_affinity = attr->cpu_affinity;
    } else {
        g_manager.sched_mode = RT_TIMER_SCHED_MULTI;
        g_manager.clock_type = RT_CLOCK_MONOTONIC;
        g_manager.cpu_affinity = -1;
    }

    g_manager.fd = open(RT_TIMER_DEV_PATH, O_RDWR | O_CLOEXEC);
    if (g_manager.fd < 0) {
        fprintf(stderr, "rt_timer: failed to open %s (%s)\n",
                RT_TIMER_DEV_PATH, strerror(errno));
        fprintf(stderr, "         Is the kernel module loaded?\n");
        return -1;
    }

    g_manager.init_count = 1;
    g_manager.running    = 0;
    g_manager.merged_slot_count = 0;
    g_manager.merged_kernel_id  = 0;
    g_manager.merged_gcd_ns     = 0;
    g_manager.merged_tick       = 0;

    return 0;
}

void rt_timer_fini(void)
{
    if (g_manager.init_count <= 0)
        return;

    g_manager.init_count--;
    if (g_manager.init_count > 0)
        return;

    if (g_manager.running)
        rt_timer_manager_stop();

    /* 清理 merged 模式内核定时器 */
    if (g_manager.sched_mode == RT_TIMER_SCHED_MERGED && g_manager.merged_kernel_id > 0) {
        dev_ioctl(g_manager.fd, RT_TIMER_IOC_DESTROY, &g_manager.merged_kernel_id);
        g_manager.merged_kernel_id = 0;
    }

    if (g_manager.fd >= 0) {
        close(g_manager.fd);
        g_manager.fd = -1;
    }
}

int rt_timer_create(const rt_timer_attr_t *attr,
                    rt_timer_handle_t **handle)
{
    struct rt_timer_handle *h;
    int ret;

    if (!attr || !handle) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MERGED && attr->mode == RT_TIMER_MODE_ONESHOT) {
        /* merged 模式暂不支持单次模式，退化到 multi */
        /* 实际上 merged 可以支持单次，这里开放支持 */
    }

    h = calloc(1, sizeof(*h));
    if (!h)
        return -1;

    h->callback    = attr->callback;
    h->user_data   = attr->user_data;
    h->mode        = attr->mode;
    h->interval_ns = attr->interval_ns;
    h->state       = RT_TIMER_STATE_STOPPED;
    h->valid       = 1;

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        /* --- MULTI 模式: 走内核 IOCTL --- */
        struct rt_timer_create_params params;
        memset(&params, 0, sizeof(params));
        params.mode        = attr->mode;
        params.clock_type  = attr->clock_type;
        params.interval_ns = attr->interval_ns;

        ret = dev_ioctl(g_manager.fd, RT_TIMER_IOC_CREATE, &params);
        if (ret < 0) {
            int saved = errno;
            free(h);
            errno = saved;
            return -1;
        }

        h->timer_id  = params.timer_id;
        h->clock_type = attr->clock_type;

        /* 注册到全局 handle 表 */
        pthread_mutex_lock(&g_manager.handles_lock);
        if (params.timer_id < MAX_MANAGED_HANDLES)
            g_manager.multi_handles[params.timer_id] = h;
        pthread_mutex_unlock(&g_manager.handles_lock);

    } else {
        /* --- MERGED 模式: 先注册到内部槽位，稍后 start 时统一重建内核定时器 --- */
        h->clock_type = g_manager.clock_type;
        ret = merged_add_handle(h);
        if (ret < 0) {
            free(h);
            errno = -ret;
            return -1;
        }
    }

    *handle = h;
    return 0;
}

int rt_timer_start(rt_timer_handle_t *handle)
{
    if (!handle || !handle->valid) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        if (dev_ioctl(g_manager.fd, RT_TIMER_IOC_START, &handle->timer_id) < 0)
            return -1;
        handle->state = RT_TIMER_STATE_RUNNING;
        return 0;
    }

    /* MERGED 模式 */
    handle->state = RT_TIMER_STATE_RUNNING;
    return merged_recalc_and_restart();
}

int rt_timer_stop(rt_timer_handle_t *handle)
{
    if (!handle || !handle->valid) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        if (dev_ioctl(g_manager.fd, RT_TIMER_IOC_STOP, &handle->timer_id) < 0)
            return -1;
        handle->state = RT_TIMER_STATE_STOPPED;
        return 0;
    }

    /* MERGED 模式 */
    handle->state = RT_TIMER_STATE_STOPPED;
    pthread_mutex_lock(&g_manager.handles_lock);
    int idx = (int)handle->timer_id;
    if (idx >= 0 && idx < g_manager.merged_slot_count)
        g_manager.merged_slots[idx].tick_count = 0;
    pthread_mutex_unlock(&g_manager.handles_lock);

    return merged_recalc_and_restart();
}

int rt_timer_pause(rt_timer_handle_t *handle)
{
    if (!handle || !handle->valid) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        if (dev_ioctl(g_manager.fd, RT_TIMER_IOC_PAUSE, &handle->timer_id) < 0)
            return -1;
        handle->state = RT_TIMER_STATE_PAUSED;
        return 0;
    }

    handle->state = RT_TIMER_STATE_PAUSED;
    return merged_recalc_and_restart();
}

int rt_timer_resume(rt_timer_handle_t *handle)
{
    if (!handle || !handle->valid) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        if (dev_ioctl(g_manager.fd, RT_TIMER_IOC_RESUME, &handle->timer_id) < 0)
            return -1;
        handle->state = RT_TIMER_STATE_RUNNING;
        return 0;
    }

    handle->state = RT_TIMER_STATE_RUNNING;
    return merged_recalc_and_restart();
}

int rt_timer_set(rt_timer_handle_t *handle,
                 uint64_t interval_ns,
                 enum rt_timer_mode mode)
{
    if (!handle || !handle->valid) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        struct rt_timer_set_params params;
        params.timer_id    = handle->timer_id;
        params.interval_ns = interval_ns;
        params.mode        = mode;

        if (dev_ioctl(g_manager.fd, RT_TIMER_IOC_SET, &params) < 0)
            return -1;

        handle->interval_ns = interval_ns;
        handle->mode        = mode;
        return 0;
    }

    /* MERGED 模式 */
    handle->interval_ns = interval_ns;
    handle->mode        = mode;

    /* 更新触发阈值 */
    if (g_manager.merged_gcd_ns > 0) {
        pthread_mutex_lock(&g_manager.handles_lock);
        int idx = (int)handle->timer_id;
        if (idx >= 0 && idx < g_manager.merged_slot_count) {
            g_manager.merged_slots[idx].trigger_at = interval_ns / g_manager.merged_gcd_ns;
            g_manager.merged_slots[idx].tick_count = 0;
        }
        pthread_mutex_unlock(&g_manager.handles_lock);
    }

    return merged_recalc_and_restart();
}

int rt_timer_destroy(rt_timer_handle_t **handle)
{
    int ret = 0;

    if (!handle || !*handle || !(*handle)->valid) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        ret = dev_ioctl(g_manager.fd, RT_TIMER_IOC_DESTROY, &(*handle)->timer_id);

        pthread_mutex_lock(&g_manager.handles_lock);
        if ((*handle)->timer_id < MAX_MANAGED_HANDLES)
            g_manager.multi_handles[(*handle)->timer_id] = NULL;
        pthread_mutex_unlock(&g_manager.handles_lock);

    } else {
        merged_remove_handle(*handle);
        ret = merged_recalc_and_restart();
    }

    (*handle)->valid = 0;
    free(*handle);
    *handle = NULL;

    return ret;
}

int rt_timer_get_status(rt_timer_handle_t *handle,
                        struct rt_timer_status *status)
{
    if (!handle || !handle->valid || !status) {
        errno = EINVAL;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        status->timer_id = handle->timer_id;
        return dev_ioctl(g_manager.fd, RT_TIMER_IOC_STATUS, status);
    }

    /* MERGED 模式：返回影子状态 */
    status->timer_id    = handle->timer_id;
    status->state       = handle->state;
    status->mode        = handle->mode;
    status->interval_ns = handle->interval_ns;
    status->expires_ns  = g_manager.merged_gcd_ns * g_manager.merged_tick;
    status->miss_count  = 0;
    return 0;
}

int rt_timer_get_max_count(void)
{
    uint32_t max = 0;

    if (g_manager.fd < 0) {
        errno = EBADF;
        return -1;
    }

    if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
        if (dev_ioctl(g_manager.fd, RT_TIMER_IOC_MAX_COUNT, &max) < 0)
            return -1;
        return (int)max;
    }

    return MAX_MANAGED_HANDLES;
}

double rt_timer_nanos_to_sec(uint64_t ns)
{
    return (double)ns / 1000000000.0;
}

uint64_t rt_timer_sec_to_nanos(double sec)
{
    return (uint64_t)(sec * 1000000000.0);
}

/* ======================== Timer Manager 事件循环 ======================== */

static void *timer_manager_thread(void *arg)
{
    (void)arg;
    struct rt_timer_event event;
    ssize_t n;
    int ret;
    struct pollfd pfd;

    pfd.fd     = g_manager.fd;
    pfd.events = POLLIN;

    while (g_manager.running) {
        ret = poll(&pfd, 1, 500);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (!g_manager.running)
            break;

        if (ret == 0)
            continue;

        n = read(g_manager.fd, &event, sizeof(event));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if ((size_t)n < sizeof(event))
            continue;

        if (g_manager.sched_mode == RT_TIMER_SCHED_MULTI) {
            /* --- MULTI：直接查找 handle 分发 --- */
            pthread_mutex_lock(&g_manager.handles_lock);
            if (event.timer_id < MAX_MANAGED_HANDLES) {
                struct rt_timer_handle *h = g_manager.multi_handles[event.timer_id];
                if (h && h->valid && h->callback) {
                    rt_timer_callback_t cb = h->callback;
                    uint32_t tid = event.timer_id;
                    uint64_t t_ns = event.trigger_time_ns;
                    uint64_t seq = event.sequence;
                    void *ud = h->user_data;
                    pthread_mutex_unlock(&g_manager.handles_lock);
                    cb(tid, t_ns, seq, ud);
                    continue;
                }
            }
            pthread_mutex_unlock(&g_manager.handles_lock);

        } else {
            /* --- MERGED：走分频分发 --- */
            merged_dispatch(event.trigger_time_ns, event.sequence);
        }
    }

    return NULL;
}

int rt_timer_manager_run(void)
{
    if (g_manager.fd < 0) {
        errno = EBADF;
        return -1;
    }

    if (g_manager.running)
        return 0;

    g_manager.running = 1;

    if (pthread_create(&g_manager.thread, NULL,
                       timer_manager_thread, NULL) != 0) {
        g_manager.running = 0;
        return -1;
    }

    /* CPU 亲和性绑定 */
    if (g_manager.cpu_affinity >= 0) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(g_manager.cpu_affinity, &cpuset);

        int ret = pthread_setaffinity_np(g_manager.thread,
                                         sizeof(cpu_set_t), &cpuset);
        if (ret != 0) {
            fprintf(stderr, "rt_timer: failed to bind to CPU %d (%s)\n",
                    g_manager.cpu_affinity, strerror(ret));
            /* 非致命，继续运行 */
        }
    }

    pthread_detach(g_manager.thread);
    return 0;
}

void rt_timer_manager_stop(void)
{
    g_manager.running = 0;
}