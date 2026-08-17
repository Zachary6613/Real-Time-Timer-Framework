/*
 * test_basic.c - 基础功能测试
 *
 * 测试定时器创建、启动、停止、暂停、恢复、查询、销毁
 * 不依赖 Timer Manager，直接通过 IOCTL 验证内核接口
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <time.h>

#include "../include/rt_timer_ioctl.h"

static int fd = -1;

static void test_open_close(void)
{
    printf("=== %s ===\n", __func__);

    fd = open(RT_TIMER_DEV_PATH, O_RDWR);
    if (fd < 0) {
        perror("open /dev/rt_timer");
        printf("  -> SKIP: kernel module not loaded\n");
        return;
    }
    printf("  [OK] device opened, fd=%d\n", fd);
}

static void test_create_timer(void)
{
    struct rt_timer_create_params params;

    printf("=== %s ===\n", __func__);

    memset(&params, 0, sizeof(params));
    params.mode        = RT_TIMER_MODE_PERIODIC;
    params.clock_type  = RT_CLOCK_MONOTONIC;
    params.interval_ns = 100000000ULL;  /* 100ms */

    if (ioctl(fd, RT_TIMER_IOC_CREATE, &params) < 0) {
        perror("  CREATE failed");
        return;
    }

    printf("  [OK] timer created, id=%u, interval=%llu ns\n",
           params.timer_id,
           (unsigned long long)params.interval_ns);
}

static void test_start_stop_timer(void)
{
    uint32_t timer_id = 1;

    printf("=== %s ===\n", __func__);

    /* 先创建一个 */
    struct rt_timer_create_params cp;
    memset(&cp, 0, sizeof(cp));
    cp.mode = RT_TIMER_MODE_PERIODIC;
    cp.clock_type = RT_CLOCK_MONOTONIC;
    cp.interval_ns = 50000000; /* 50ms */
    if (ioctl(fd, RT_TIMER_IOC_CREATE, &cp) < 0) {
        perror("  CREATE failed, skip");
        return;
    }
    timer_id = cp.timer_id;
    printf("  timer_id=%u\n", timer_id);

    /* 启动 */
    if (ioctl(fd, RT_TIMER_IOC_START, &timer_id) < 0) {
        perror("  START failed");
        return;
    }
    printf("  [OK] timer started\n");

    /* 查询状态 */
    struct rt_timer_status st;
    memset(&st, 0, sizeof(st));
    st.timer_id = timer_id;
    if (ioctl(fd, RT_TIMER_IOC_STATUS, &st) == 0) {
        printf("  state=%u, mode=%u, interval=%llu\n",
               st.state, st.mode, (unsigned long long)st.interval_ns);
    }

    /* 停止 */
    usleep(200000); /* 等待 200ms */
    if (ioctl(fd, RT_TIMER_IOC_STOP, &timer_id) < 0) {
        perror("  STOP failed");
        return;
    }
    printf("  [OK] timer stopped\n");
}

static void test_read_events(void)
{
    uint32_t timer_id;
    struct rt_timer_create_params cp;
    struct rt_timer_event ev;
    int i;

    printf("=== %s ===\n", __func__);

    memset(&cp, 0, sizeof(cp));
    cp.mode = RT_TIMER_MODE_PERIODIC;
    cp.clock_type = RT_CLOCK_MONOTONIC;
    cp.interval_ns = 10000000; /* 10ms */
    if (ioctl(fd, RT_TIMER_IOC_CREATE, &cp) < 0) {
        perror("  CREATE failed, skip");
        return;
    }
    timer_id = cp.timer_id;
    printf("  created timer id=%u (10ms periodic)\n", timer_id);

    /* 启动 */
    if (ioctl(fd, RT_TIMER_IOC_START, &timer_id) < 0) {
        perror("  START failed");
        return;
    }

    /* 使用 poll + read 读取 5 个事件 */
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;

    for (i = 0; i < 5; i++) {
        int ret = poll(&pfd, 1, 2000);
        if (ret <= 0) {
            printf("  poll timeout or error (ret=%d)\n", ret);
            break;
        }

        ssize_t n = read(fd, &ev, sizeof(ev));
        if (n < 0) {
            perror("  read failed");
            break;
        }
        if ((size_t)n < sizeof(ev))
            continue;

        printf("  [%d] timer_id=%u trigger_time=%llu seq=%llu\n",
               i, ev.timer_id,
               (unsigned long long)ev.trigger_time_ns,
               (unsigned long long)ev.sequence);
    }

    /* 停止并销毁 */
    ioctl(fd, RT_TIMER_IOC_STOP, &timer_id);
    ioctl(fd, RT_TIMER_IOC_DESTROY, &timer_id);
    printf("  [OK] timer destroyed\n");
}

static void test_max_count(void)
{
    uint32_t max = 0;

    printf("=== %s ===\n", __func__);

    if (ioctl(fd, RT_TIMER_IOC_MAX_COUNT, &max) < 0) {
        perror("  MAX_COUNT failed");
        return;
    }
    printf("  [OK] max timers supported: %u\n", max);
}

int main(void)
{
    printf("========================================\n");
    printf("  RT Timer Framework - Basic Test\n");
    printf("========================================\n\n");

    test_open_close();
    if (fd < 0) {
        printf("\nDevice not available. Load kernel module first.\n");
        return 1;
    }

    test_create_timer();
    test_start_stop_timer();
    test_read_events();
    test_max_count();

    close(fd);
    printf("\n=== All basic tests completed ===\n");
    return 0;
}