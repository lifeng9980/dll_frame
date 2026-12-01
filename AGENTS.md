# AGENTS.md

`IR SDK`（C++20，Windows x64 / Linux x86_64 源码可移植）是面向红外探测器自动化测试与图像分析的**纯 C ABI 双动态库框架**（`IR_analysis` + `IR_station`）。文档采用 4 份单一真相源：`AGENTS.md`（架构与开发规范）、[SDK.md](SDK.md)（客户总览）、[客户接入说明.md](docs/客户接入说明.md) 与 [研发与算法指南.md](docs/研发与算法指南.md)。

---

## 1. 定位与收束红线（Non-Goals）

- **不做 UI/HMI 与工单**：界面交互、良率阈值与工单编排留在上位机；SDK 只暴露纯 C ABI 与 CLI，并在失败/取消时输出诊断 `result.json`。
- **先判定需求归属**：流程表和旧上位机只作业务背景。SDK 只实现可复用的设备、采集、算法和执行契约；产品特定的自动找点/寻优、人工确认与试验计划由上位机或测试应用编排，不据此新增 SDK 专属控制流。
- **研发期直接演进接口**：尚未发布的 ABI/API 按当前设计直接调整，不增加兼容入口；既有指标口径只在已对外承诺后作为兼容约束。
- **设计与验证范围分开**：实现继续遵守 Windows x64 / Linux x86_64 可移植约束；当前迭代只在 Windows 验证，不声称未经验证的平台已验收。
- **不拆分微库**：除 `IR_analysis`、`IR_station` 及按 `IR_plugin_abi.h` 扩展的外部算子插件外，不为单个仪器或内置算子额外拆 DLL/SO。
- **零重型运行依赖**：核心双库保持**零 Qt、零 OpenCV、零第三方运行时动态库**；`Asio 1.36.0` 与 `nlohmann/json 3.12.0` 仅作私有编译期头依赖，严禁进入 `include/`。
- **不破坏兼容语义**：已发布指标口径（如 `temporal_noise` 逐像元样本标准差 `N - 1` vs GJB 总体标准差 `N`）不得静默篡改；新能力走独立指标名或外部插件入口。

---

## 2. 目录分类与紧凑内聚约束

| 目录 | 定位与允许内容 | 禁止放入 |
|---|---|---|
| `include/` | 纯 C99/C11 稳定 ABI 头（`IR_*.h`）与可选 C++ 插件守卫 `IR_plugin_cxx.hpp` | STL/Asio/nlohmann 类型、内部实现细节 |
| `shared/` | 内部共用的最小非公开辅助（`api_common.h`、`utf8_path.h`） | 业务逻辑、硬件/采集/流程状态 |
| `analysis/` | `IR_analysis` 无状态纯数学与图像算子（`basic_stats.cpp`、`noise3d_dn.cpp`、`gb_gjb.cpp`、`composable_ops.cpp`、`spectral_ops.cpp`、`matrix_view.h`） | 硬件通信、文件/串口 IO、流程或限值判定 |
| `station/instruments/` | 扁平存放 `asio_link`、`drivers.h`、`device_lease.h`、`device_api`/`discovery` 及各仪器协议驱动 | 采集逻辑、流程编排、跨驱动互调、单对子目录 |
| `station/acquisition/` | 扁平存放 `frame_source`、`frame_queue` 与平台后端（`raw_replay_source`/`directshow_source`/`v4l2_source`） | RGB/YUV 转换、伪造帧戳、仪器/配方逻辑、单文件子目录 |
| `station/procedures/` | 流程生命周期、`recipe_{parse,instruments,runner,metrics,json}.cpp`、`metrics_{basic,standard}.cpp`、`measurement`/`save_raw` | 直接包含 `station/plugins/` 实现细节（仅组合根 `recipe_json.cpp` 可装配插件） |
| `station/plugins/` | `plugin_runtime.{h,cpp}`（`PluginMetricProvider`、进程级句柄缓存与就地零拷贝回调） | 配方流程控制流、仪器/采集后端直接依赖 |
| `examples/` · `simulators/` | 多语言客户示例、`schemav` 工位/配方模板、真实数据目录（`examples/data/{tc002a_640,s07_1280}` 不入包不跟踪）与虚拟模拟器 | 内部个人路径、内部分支/关联项目名、人工小仿真 RAW 目录 |
| `sdk_tests/` · `tools/` | 单元测试、模拟/HIL 测试与打包校验脚本（`package_sdk.py`、`verify_windows.ps1`） | — |
| `docs/` · `third_party/` | 客户接入说明与内部研发指南；`third_party/` 仅放私有头文件库 | 内部文档禁止打入客户交付包 |

### 紧凑内聚与防碎片原则
1. **禁止单文件/单对微子目录**：不为单个驱动或单文件后端创建子目录（`station/instruments/` 与 `station/acquisition/` 保持扁平）。
2. **合并微文件**：小于 ~100 行且无独立 ABI/增量编译隔离边界的头源文件应并入所属域模块，避免过度碎片化；单文件建议控制在 ~850 行以内。
3. **测试唯一真相源（SSOT）**：功能回归统一归口 `CMakeLists.txt` + `ctest`，按域合并微测试，严禁按单函数新增独立可执行目标；`examples/` 与 `sdk_tests/` 职责分离；`verify_windows.ps1` 仅负责构建/CTest 调度、二进制/版本检查、打包卫生校验与最小包内冒烟。

---

## 3. 抽象层与单向依赖红线

```text
  L5 绑定与工具    examples/ · simulators/ · tools/          (仅调用 L0 纯 C ABI)
        ▼
  L4 插件适配实现  station/plugins/                          (PluginMetricProvider；由组合根 recipe_json.cpp 注入)
        ▼
  L3 流程抽象编排  station/procedures/                       (依赖 L0、L1、L2 与 ExternalMetricResolver)
        ▼
  L2 硬件与采集    station/instruments/ | station/acquisition/ (互不依赖；均仅依赖 L0)
        ▼
  L1 纯数学计算    analysis/ (IR_analysis)                   (仅依赖 L0，零硬件/IO)
        ▼
  L0 公共纯 C ABI  include/ (IR_status.h ← IR_types.h ← IR_plugin_abi.h / IR_station.h ← IR_device.h / IR_recipe.h)
```

1. `analysis/` **严禁**引用 `station/` 任何头文件；`include/` **严禁**包含 `shared/`、`station/` 或 `third_party/`。
2. `station/instruments/` 与 `station/acquisition/` **严禁**互相引用或反向依赖 `procedures/`、`plugins/`；同层驱动/后端之间**严禁**互相引用。
3. `station/procedures/` **严禁**直接包含 `station/plugins/`（仅 `recipe_json.cpp` 可装配注入 `PluginMetricProvider`）；`station/plugins/` **严禁**直接包含 `station/acquisition/` 或 `station/instruments/`。
4. **跨 DLL 安全**：插件 `extern "C"` 回调使用 `ir_plugin_guard`；宿主回调须 `extern "C" noexcept` 全捕获；读取插件 `errBuf` 前末尾写 `'\0'`；UTF-8 路径统一复用 `shared/utf8_path.h`。
5. **打包卫生**：以 `tools/package_sdk.py` 的 `REQUIRED_CUSTOMER_FILES` / `FORBIDDEN_PACKAGE_FILES` / `FORBIDDEN_PATTERNS` 为准。

---

## 4. 构建、调试与源码追踪

```powershell
# 1. CMake windows Debug preset 配置、构建与 CTest
cmake --preset windows
cmake --build --preset windows
ctest --preset windows --output-on-failure

# 2. 全量 Windows Debug 验收（可选 -RunCom0ComHil 启用虚拟串口 HIL）
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\verify_windows.ps1 -PythonExe "<venv-python>"

# 3. Windows Release 发布验收
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\verify_windows.ps1 -Configuration Release -PythonExe "<venv-python>" -RequireClean
```

- **L5 → L0 源码追踪**：`examples/ir_recipe_cli.cpp` → `include/IR_recipe.h` → `station/procedures/recipe_json.cpp` → `recipe_{parse,instruments,runner}.cpp` → `recipe_metrics.cpp` + `metrics_{basic,standard}.cpp` → `analysis/*.cpp`。
- **调试与产物目录**：Windows Debug 统一使用 Ninja 和 `实验/build-debug`，产物放在 `bin`、`bin/plugins`、`lib`、`lib/plugins` 和 `tests/bin`。各轮迭代复用该目录。VS Code `F5` 从仓库根目录运行 `ir_run_recipe.exe --run --station 实验/debug_tc002a/station.json --recipe 实验/debug_tc002a/recipe.json --output 实验/debug_tc002a/out_dbg`。
- **客户包**：Windows 安装与打包使用 Ninja 的 `windows-release` 和 `实验/build-release`。默认离线 CTest 使用临时合成 RAW。

---

## 5. pstack 触发与对抗性审查

本项目使用 pstack 的 `interrogate`、`reframe`、`unslop` 工作流。执行前读取当前环境对应技能的 `SKILL.md`，使用实际可用的入口。

| 触发条件 | 必须执行的工作流 |
|---|---|
| 用户要求对抗性审查、多模型审查、挑战方案、压力证伪、查盲点，或明确调用 `interrogate` | 立即触发 `interrogate`，范围以用户要求为准 |
| 变更涉及纯 C ABI、跨 DLL 边界、并发与线程归属、资源生命周期、取消与失败恢复、结果发布、动态库装载或客户包，准备合入或交付 | 完成实现和域回归后、合入或交付前，必须触发 `interrogate` |
| 用户调用 `reframe`，或需求的 SDK／上位机归属和设计意图存在会影响实现的歧义 | 触发 `reframe`，依据当前源码和用户原始要求明确问题及职责 |
| 用户调用 `unslop`，或准备交付新增、实质改写的客户说明和审查报告 | 触发 `unslop`，保留作者原意、术语及验证范围 |

对抗性审查按以下要求执行。

1. 主代理先明确预期行为、审查范围、基线提交和完整差异，将相关未提交改动纳入同一冻结快照，并记录文件清单及哈希。
2. 至少安排两位独立审查代理，分别从边界输入、生命周期／故障交错、契约／兼容性等角度证伪。每位使用独立 worktree 和自己的 scratch，开测前核对同一快照。实施者自检单独记录，独立审查代理先形成反例和实测结论，再交叉核对其他报告。依据当前代理配置选择审查者，可用时使用不同模型家族。
3. 审查者保留真实入口和关键状态机，用局部回归、受控替身、回放或已有命令输出验证反例。每项发现必须给出预期、完整命令、实际输出、退出码和证据路径。纯文档问题用路径、命令和交叉引用核验。审查阶段只写各自的临时验证材料和报告，修复由主代理汇总处理。
4. 主代理在相同快照独立复跑安全可执行的失败检查，确认反例与预期矛盾后保留发现，按根因去重。报告记录被排除的发现及原因、已执行范围、受阻检查和未验证项。修复后重新冻结，复跑反例及受影响域回归。
5. 收到代理完成通知后核对实际差异与原始证据，再作合入判断。SDK 功能回归继续归口 CMake／CTest，临时证伪脚本只承担独立审查证据。实机操作遵循当前用户授权和台架规程。
6. 技能入口、独立隔离或审查者数量不足时，先查找当前可用替代入口，报告实际限制并继续可执行工作，将缺失环节明确标为未执行。
