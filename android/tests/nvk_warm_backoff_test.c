// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 宿主单测：预热让路的前台压力窗口（纯 C，无平台依赖、无 GPU）。
//   100 ms 窗口内活跃、超时衰减、backoff_ms=0 旁路、压力置位退让 / 清位恢复。
#include "nvn_vk_warm_backoff.h"
#include <stdio.h>
#include <time.h>

static unsigned checks, failures;
#define CHECK(test) do { ++checks; if (!(test)) { ++failures; fprintf(stderr, "FAIL:%d: %s\n", __LINE__, #test); } } while (0)

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void nap_ms(long ms) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = ms * 1000000L};
    nanosleep(&ts, NULL);
}

int main(void) {
    const uint64_t t = 5000000000ull;   // 任取一个单调钟读数；下面全部用注入时间做确定性判定
    _Atomic uint64_t stamp = 0;

    // 平台缺省退让与规范预热并发路数：OHOS 20 ms / 2 路，其它平台 0 / 0（沿用大核上限）。
#ifdef __OHOS__
    CHECK(NVK_WARM_BACKOFF_DEFAULT_MS == 20);
    CHECK(NVK_CANON_WARM_WORKERS_DEFAULT == 2);
    CHECK(nvk_canon_warm_workers_resolve(4, NVK_CANON_WARM_WORKERS_DEFAULT) == 2);
#else
    CHECK(NVK_WARM_BACKOFF_DEFAULT_MS == 0);
    CHECK(NVK_CANON_WARM_WORKERS_DEFAULT == 0);
    CHECK(nvk_canon_warm_workers_resolve(4, NVK_CANON_WARM_WORKERS_DEFAULT) == 4);
#endif
    CHECK(nvk_canon_warm_workers_resolve(4, 0) == 4);
    CHECK(nvk_canon_warm_workers_resolve(4, -3) == 4);
    CHECK(nvk_canon_warm_workers_resolve(4, 1) == 1);
    CHECK(nvk_canon_warm_workers_resolve(4, 2) == 2);
    CHECK(nvk_canon_warm_workers_resolve(4, 8) == 4);
    CHECK(nvk_canon_warm_workers_resolve(1, 2) == 1);
    CHECK(nvk_canon_warm_workers_resolve(0, 2) == 1);

    // 未置位：任何读数都不活跃。
    CHECK(!nvk_warm_pressure_active_ns(&stamp, t));

    // 置位后在 100 ms 窗口内活跃（含边界前 1 ns），到 100 ms 整即衰减。
    nvk_warm_pressure_mark_ns(&stamp, t);
    CHECK(atomic_load(&stamp) == t);
    CHECK(nvk_warm_pressure_active_ns(&stamp, t));
    CHECK(nvk_warm_pressure_active_ns(&stamp, t + NVK_WARM_PRESSURE_WINDOW_NS - 1));
    CHECK(!nvk_warm_pressure_active_ns(&stamp, t + NVK_WARM_PRESSURE_WINDOW_NS));
    CHECK(!nvk_warm_pressure_active_ns(&stamp, t + NVK_WARM_PRESSURE_WINDOW_NS * 3));

    // 较旧的时间戳不能把窗口往回拨；新的置位重新武装 100 ms。
    nvk_warm_pressure_mark_ns(&stamp, t + 1000);
    nvk_warm_pressure_mark_ns(&stamp, t);
    CHECK(atomic_load(&stamp) == t + 1000);
    nvk_warm_pressure_mark_ns(&stamp, t + NVK_WARM_PRESSURE_WINDOW_NS + 5);
    CHECK(nvk_warm_pressure_active_ns(&stamp, t + NVK_WARM_PRESSURE_WINDOW_NS + 6));

    // 毫秒数夹紧：负值同 0，上限 200。
    CHECK(nvk_warm_backoff_clamp_ms(0) == 0);
    CHECK(nvk_warm_backoff_clamp_ms(-5) == 0);
    CHECK(nvk_warm_backoff_clamp_ms(7) == 7);
    CHECK(nvk_warm_backoff_clamp_ms(999) == NVK_WARM_BACKOFF_MAX_MS);

    // backoff_ms=0 旁路：压力窗口有效 / 首遇排队都不退让。
    const uint64_t active_at = t + NVK_WARM_PRESSURE_WINDOW_NS + 6;
    CHECK(nvk_warm_pressure_active_ns(&stamp, active_at));
    CHECK(!nvk_warm_backoff_due(0, &stamp, active_at, 1));
    CHECK(!nvk_warm_backoff_due(0, &stamp, active_at, 0));
    CHECK(!nvk_warm_backoff_due(-1, &stamp, active_at, 1));

    // 压力窗口有效 → 退让；压力自然衰减且无首遇需求 → 恢复不退让。
    CHECK(nvk_warm_backoff_due(5, &stamp, active_at, 0));
    CHECK(!nvk_warm_backoff_due(5, &stamp, active_at + NVK_WARM_PRESSURE_WINDOW_NS, 0));
    // 只有首遇排队（无压力）→ 仍然退让；排队清空 → 恢复。
    CHECK(nvk_warm_backoff_due(5, &stamp, active_at + NVK_WARM_PRESSURE_WINDOW_NS, 1));
    CHECK(!nvk_warm_backoff_due(5, &stamp, active_at + NVK_WARM_PRESSURE_WINDOW_NS, 0));

    // 模拟 worker：置位压力 → 按 backoff_ms 循环睡到压力窗口过期；逐次计数、最后自然恢复。
    _Atomic uint64_t live = 0;
    nvk_warm_pressure_mark_ns(&live, mono_ns());
    unsigned sleeps = 0;
    while (nvk_warm_backoff_due(7, &live, mono_ns(), 0)) {
        nap_ms(7);
        ++sleeps;
        if (sleeps > 200) break;   // 兜底防止坏窗口拖住单测
    }
    CHECK(sleeps >= 1);
    CHECK(sleeps <= 200);
    CHECK(!nvk_warm_pressure_active_ns(&live, mono_ns() + NVK_WARM_PRESSURE_WINDOW_NS));

    // 首遇排队置位 → 退让；清位（需求归零、无压力）→ 恢复。
    CHECK(nvk_warm_backoff_due(7, &live, mono_ns() + NVK_WARM_PRESSURE_WINDOW_NS, 1));
    CHECK(!nvk_warm_backoff_due(7, &live, mono_ns() + NVK_WARM_PRESSURE_WINDOW_NS, 0));

    if (failures) { fprintf(stderr, "nvk_warm_backoff_test: %u checks, %u FAIL\n", checks, failures); return 1; }
    printf("PASS: nvk_warm_backoff_test %u checks\n", checks);
    return 0;
}
