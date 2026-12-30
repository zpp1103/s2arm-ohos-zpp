// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 通道外交段笔数缺省按平台（nvn_plat.h NVK_SPLIT_DRAWS_DEFAULT，rp_exec.c rp_split_draws 的初值）：
// 不带 S2A_TEST_ANDROID_SPLIT（非安卓）为 300，带上（安卓）为 64。t_nvn_replay 整套编的是安卓笔数，这里补非安卓那一档。
// 编译期核：native-test-nvn_replay 里按两档各编一遍（T_EXPECT_SPLIT 给期望值），期望写反必须编不过（负对照）。
#include "nvn_plat.h"
#ifndef T_EXPECT_SPLIT
#error "需要 -DT_EXPECT_SPLIT=<期望笔数>"
#endif
_Static_assert(NVK_SPLIT_DRAWS_DEFAULT == T_EXPECT_SPLIT, "交段笔数缺省值与期望不符");
#if defined(__OHOS__)
_Static_assert(NVK_SPLIT_IDLE_PASS_DEFAULT == 64, "鸿蒙仍需保留通道内空闲交段");
_Static_assert(NVK_SPLIT_PASSES_DEFAULT == 48 && NVK_SPLIT_PASSES_WAIT_DEFAULT == 1, "鸿蒙缺省按 48 通道切段并限 1 段在途");
#else
_Static_assert(NVK_SPLIT_IDLE_PASS_DEFAULT == 0, "其余平台缺省不在通道内空闲交段");
_Static_assert(NVK_SPLIT_PASSES_DEFAULT == 0 && NVK_SPLIT_PASSES_WAIT_DEFAULT == 0, "其余平台缺省关闭按通道数切段");
#endif
int main(void) { return 0; }
