/*
 * test_manager.c - Timer Manager 集成测试 (两种调度模式)
 *
 * 通过命令行参数选择模式：
 *   ./test_manager multi    - 独立 hrtimer 模式 (默认)
 *   ./test_manager merged   - 合并分频模式
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include "../include/rt_timer.h"

static volatile int g_timer1_count = 0;
static volatile int g_timer2_count = 0;
static int g_test_sec = 4;

static void timer1_cb(uint32_t timer_id, uint64_t trigger_time_ns,
                      uint64_t sequence, void *user_data)
{
    (void)user_data;
    g_timer1_count++;
    printf("[CB timer1] id=%u seq=%llu trigger_ns=%llu count=%d\n",
           timer_id,
           (unsigned long long)sequence,
           (unsigned long long)trigger_time_ns,
           g_timer1_count);
}

static void timer2_cb(uint32_t timer_id, uint64_t trigger_time_ns,
                      uint64_t sequence, void *user_data)
{
    (void)user_data;
    g_timer2_count++;
    printf("[CB timer2] id=%u seq=%llu trigger_ns=%llu count=%d\n",
           timer_id,
           (unsigned long long)sequence,
           (unsigned long long)trigger_time_ns,
           g_timer2_count);
}

static int run_test(const char *mode_name, enum rt_timer_sched_mode sched_mode)
{
    rt_timer_handle_t *h1 = NULL, *h2 = NULL;
    rt_timer_attr_t attr;
    struct rt_timer_status st;
    rt_timer_init_attr_t init_attr = {
        .sched_mode = sched_mode,
        .clock_type = RT_CLOCK_MONOTONIC,
    };

    g_timer1_count = 0;
    g_timer2_count = 0;

    printf("\n============================================\n");
    printf("  Test Mode: %s\n", mode_name);
    printf("============================================\n\n");

    /* 1. 初始化 */
    printf("[1] rt_timer_init(%s)... ", mode_name);
    if (rt_timer_init(&init_attr) < 0) {
        printf("FAILED: %s\n", strerror(errno));
        return -1;
    }
    printf("OK\n");

    /* 2. 创建 timer1 (100ms 周期) */
    printf("[2] create timer1 (100ms periodic)... ");
    memset(&attr, 0, sizeof(attr));
    attr.mode        = RT_TIMER_MODE_PERIODIC;
    attr.clock_type  = RT_CLOCK_MONOTONIC;
    attr.interval_ns = rt_timer_sec_to_nanos(0.1);
    attr.callback    = timer1_cb;
    attr.user_data   = NULL;

    if (rt_timer_create(&attr, &h1) < 0) {
        printf("FAILED: %s\n", strerror(errno));
        return -1;
    }
    printf("OK\n");

    /* 3. 创建 timer2 (200ms 周期) */
    printf("[3] create timer2 (200ms periodic)... ");
    memset(&attr, 0, sizeof(attr));
    attr.mode        = RT_TIMER_MODE_PERIODIC;
    attr.clock_type  = RT_CLOCK_MONOTONIC;
    attr.interval_ns = rt_timer_sec_to_nanos(0.2);
    attr.callback    = timer2_cb;
    attr.user_data   = NULL;

    if (rt_timer_create(&attr, &h2) < 0) {
        printf("FAILED: %s\n", strerror(errno));
        return -1;
    }
    printf("OK\n");

    /* 4. 查询最大定时器数 */
    {
        int max = rt_timer_get_max_count();
        printf("[*] max timers: %d\n", max);
    }

    /* 5. 启动 Timer Manager */
    printf("[4] start Timer Manager... ");
    if (rt_timer_manager_run() < 0) {
        printf("FAILED: %s\n", strerror(errno));
        return -1;
    }
    printf("OK\n");

    /* 6. 启动定时器 */
    printf("[5] start timers...\n");
    if (rt_timer_start(h1) < 0)
        printf("  timer1 FAILED: %s\n", strerror(errno));
    else
        printf("  [OK] timer1 started (100ms)\n");

    if (rt_timer_start(h2) < 0)
        printf("  timer2 FAILED: %s\n", strerror(errno));
    else
        printf("  [OK] timer2 started (200ms)\n");

    /* 7. 运行 */
    printf("[6] running for %d seconds...\n", g_test_sec);
    sleep(g_test_sec);

    /* 8. 停止 */
    printf("[7] stopping...\n");
    rt_timer_stop(h1);
    rt_timer_stop(h2);
    printf("  OK\n");

    /* 9. 状态查询 */
    printf("[8] status:\n");
    memset(&st, 0, sizeof(st));
    if (rt_timer_get_status(h1, &st) == 0)
        printf("  timer1: state=%u mode=%u interval=%llu miss=%llu\n",
               st.state, st.mode,
               (unsigned long long)st.interval_ns,
               (unsigned long long)st.miss_count);

    memset(&st, 0, sizeof(st));
    if (rt_timer_get_status(h2, &st) == 0)
        printf("  timer2: state=%u mode=%u interval=%llu miss=%llu\n",
               st.state, st.mode,
               (unsigned long long)st.interval_ns,
               (unsigned long long)st.miss_count);

    /* 10. 销毁 */
    printf("[9] destroy... ");
    rt_timer_destroy(&h1);
    rt_timer_destroy(&h2);
    printf("OK\n");

    /* 11. fini */
    printf("[10] rt_timer_fini... ");
    rt_timer_fini();
    printf("OK\n");

    printf("\n--- Results (%s) ---\n", mode_name);
    printf("  timer1 (100ms): %d times\n", g_timer1_count);
    printf("  timer2 (200ms): %d times\n", g_timer2_count);
    printf("  ratio (should be ~2.0): %.2f\n",
           g_timer1_count > 0 ? (double)g_timer1_count / g_timer2_count : 0);

    return 0;
}

int main(int argc, char *argv[])
{
    enum rt_timer_sched_mode mode = RT_TIMER_SCHED_MULTI;
    const char *mode_name = "multi";

    if (argc > 1) {
        if (strcmp(argv[1], "merged") == 0) {
            mode = RT_TIMER_SCHED_MERGED;
            mode_name = "merged";
        } else if (strcmp(argv[1], "multi") == 0) {
            mode = RT_TIMER_SCHED_MULTI;
            mode_name = "multi";
        } else {
            fprintf(stderr, "Usage: %s [multi|merged]\n", argv[0]);
            return 1;
        }
    }

    if (argc > 2) {
        g_test_sec = atoi(argv[2]);
        if (g_test_sec <= 0) g_test_sec = 4;
    }

    /* 先卸载模块再加载，确保干净状态 */
    return run_test(mode_name, mode);
}