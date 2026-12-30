# OHOS Fork 说明（`zpp1103/s2arm-ohos-zpp`）

本仓库 `zpp1103/s2arm-ohos-zpp` 是基于 [jhaizhou-ops/S2Arm](https://github.com/jhaizhou-ops/S2Arm)（上游基线提交 `86520812e`）的非官方 HarmonyOS / OpenHarmony 移植衍生分支。

## 开源许可与归属

- 本分支继续遵循 **Apache License 2.0**，完整保留上游根目录 `LICENSE`、`NOTICE` 及所有第三方组件的原始许可与版权声明。
- 本分支新增的源码文件均标注 `SPDX-License-Identifier: Apache-2.0`。

## 主要衍生改动范围（Apache-2.0 §4(b) 变更说明）

- **`ohos/app/`**：新增 HarmonyOS / OpenHarmony ArkTS 开发外壳、游戏库界面、触控与手柄输入、存档导入导出、诊断页及 `ohos/tools/build_shell.py` 构建脚本。
- **`ohos/`**：扩展宿主运行时、音频输出（OHAudio）、H.264 视频解码参考帧探测/重播、线程 QoS 与性能提示适配、CMake/链接脚本（含 `LowLevelMonitor` 放核包装）及纯叶 `x18` 重命名 Unicorn 回归测试。
- **`android/native/` & `graphics/`**：增强 Vulkan/NVN 后端在 OHOS / Maleoon 驱动上的兼容性与稳定性，包括按通道数背压切段默认策略与剩余通道阶梯放宽（`nvk_split_passes`）、提交号级操作/时间戳诊断、非一致控制流屏障改写、分离贴图空槽默认事实处理、反馈快照拷贝合批、预热退避/早停及配套单元测试。
- **`runtime/` & `compat/` & `services/`**：补齐 OHOS 缺省单核互斥（`VCORE_ON=1`）阻塞放核全链路（保留 `S2A_VCORE=0` 回退）、新增 OHOS 专属纯叶函数局部 `x18` 寄存器重命名优化（`x18_leaf_rename`，支持 `S2A_REWRITE_X18_RENAME=0` 关闭）、适配 `RTLD_LOCAL` 弱符号直引、无锁快路径、线程回溯诊断、VMA 背板身份探查与 RomFS 读取缓存口径。

## 免责与合规声明

- **仅含源代码**：本仓库不包含任何商业游戏本体、游戏资源、系统固件、解密密钥、设备签名证书、私钥或预编译二进制包。
- **不含厂商专有 SDK**：性能提示相关接口（如 HMS GameServiceKit / OpenGTX）仅使用 `__has_include` 条件编译与运行期动态加载（`dlopen`/`dlsym`），仓库内不包含任何厂商专有 SDK 头文件或库文件。
- **本地签名提示**：`ohos/app/build-profile.json5` 已清空 `signingConfigs`。在真机调试构建时，请仅在本地环境自行配置签名证书与 profile，**切勿将签名证书、私钥、密码或本机路径提交到版本库**。
- **商标声明**：文档或代码中如涉及第三方平台、系统或架构名称，仅用于描述兼容性与技术适配范围，其商标权归各自权利人所有。
