# pime-core 进度

更新：2026-12-27

## 内核与运行时极限低延迟优化（2026-12-27）

- **背景与需求**：Windows 11（MinGW Release / MSVC Ninja / WAMR / Lua 5.4）环境下用户反馈延迟偏高，要求极限优化内核与插件链路开销。
- **核心改动**：
  - `Workspace`（`src/capabilities/workspace/workspace.{hpp,cpp}`）：按已编码原始 CBOR 保存 `key_wire`/`val_wire`，`set_raw` 跳过无变化写入；`encode_snapshot` 将 ≤64 B 小键前置、大数组置尾，直接 `memcpy` 拼接，避免全表反复重建 `codec::Value`。
  - `Store`（`src/capabilities/store/store.{hpp,cpp}`）：维护增量 `used_bytes`，`scan()` 改 `lower_bound` 有序前缀查找，`save_locked()` 直接流式写 CBOR。
  - `Core`（`src/core/core.{hpp,cpp}`、`src/host/plugin_instance.hpp`）：新增 `process_view()` 零拷贝输出，将 `workspace` 移至根帧最后一位（第 12 键）使插件 O(1) 切取；`Session::state_wire` 保留原始 CBOR 字节；`ingest_output_raw()` 原地解析输出帧零堆分配。
  - 运行时与能力直通（`src/host/host_ops.hpp`、`src/core/host_bridge.cpp`、`src/host/wasm/wasm_instance.cpp`、`src/host/lua/lua_instance.cpp`）：为 `time` 和 `store.{get,set,del,scan,flush}` 建立无 CBOR 直通虚函数快路径；WASM 缓存 `native_mem_base_`；Lua 缓存注册表引用并对 `workspace`/`context`/`config` 启用惰性元表按需解码。
  - 启动优化（`src/host/package.{hpp,cpp}`、`src/core/generation.cpp`）：`plugin-hash-cache.txt` 改为在 `generation_activate` 与 `~PackageManager()` 统一落盘，消除启动阶段 21 次重复写盘。
- **验证**：`include/pime/` C ABI 零改动、非 `src/platform/` 目录零平台宏；MinGW `pime_tests` 1/1（0.80 s）及 `pime-win` 7/7 端到端测试全绿；整链 9,009 次插件调用下内核总开销降至 ~51 ms（~5.7 μs/call）。

## 环境与需求

用户在 Windows 11 + MinGW-w64 (GCC 15.2.0) 环境下，要求按 `docs/core.md`、
`docs/plugin.md`、`docs/structure.md` 完成整个 core 的原生库实现：完整、无遗漏，
允许自主设计，但不过度设计。仓库内没有第三方运行时（OpenSSL / curl / lws /
Opus / WAMR / Lua），因此这些能力在构建时编译为显式 `PIME_UNSUPPORTED`，
不静默降级。

后续（2026-11-13）宿主侧要求让 WASM 插件链真正运行：把 WAMR 2.4.1 源码放在
`pime-android/third_party/wamr`，用真实库链接 core 的 WASM 适配层，在 Windows
宿主上跑通插件包加载与整条拼音链。此举发现并修复了若干 core 缺陷（见下）。

## 已完成

| 模块 | 内容 |
|---|---|
| 公共 ABI | 35 个导出符号；struct `size/version`；句柄 `(generation<<32)|index` |
| util | 状态名、SemVer 与约束、base64、SHA-256、UTF-8 标量、安全相对路径 |
| codec | CBOR 编解码与 canonical 编码、YAML 子集、清单校验、包哈希、签名文本 |
| phl | 缓冲池、上下文缓存、channel、mutex/condvar、shared_buffer、插件线程 |
| platform | 文件/目录、动态库、单调/墙钟时间、随机、路径 |
| capabilities | 14 个能力域；OpenSSL/curl/lws/Opus 存在时启用，否则 UNSUPPORTED |
| host | 包扫描/验签/安装；native 插件 vtable、host 回调（check/invoke/emit） |
| host/wasm | WAMR 2.4.1 适配：模块加载/实例化、scratch 与池化输出缓冲、全部 host import；真实库上联调通过（快速解释器） |
| host/lua | Lua 5.4 适配：受限分配器与指令预算、CBOR↔table、全部 `pime.*` 能力 |
| core | 会话、插件链、代、命令、异步事件、emit 队列、停止时清理 |
| hal | 全部 C 入口、结构校验、UTF-8/NUL 校验、sink 分发、异常拦截 |
| tools | pimepack（pack/sign/verify/info）、pimelint、pimeabi（基线检查）、pimebench |
| SDK / schema | native、WASM、Lua 头/桩、PimePlugin.cmake、JSON Schema、CDDL、ABI 基线 |
| examples | native / WASM / Lua 三个同行为参考插件 + 最小控制台宿主 |
| tests | 21 项契约测试全部通过（含 native 插件端到端与代切换） |

## 运行方式

```sh
cmake -S . -B build/check -G "MinGW Makefiles" -DPIME_BUILD_TESTS=ON
cmake --build build/check -j 8
PATH="/d/mingw64/bin:$PATH" ./build/check/tests/pime_tests.exe

cmake -S . -B build/tools -G "MinGW Makefiles" -DPIME_BUILD_TOOLS=ON
cmake --build build/tools -j 8
./build/tools/tools/pimeabi.exe check schema/abi.txt

# 示例（独立构建，链接已构建的 core）
cmake -S examples -B build/examples -G "MinGW Makefiles" \
      -DPIME_CORE_LIBRARY_DIR=build/check
cmake --build build/examples -j 8
cmake --build build/examples --target pime_uppercase_package
printf 'hello\n' | ./build/examples/hosts/minimal/pime_minimal_host.exe \
    build/examples/plugins/native/package/pime-plugin-pime-uppercase-1.0.0 \
    pime-uppercase build/examples/data
```

## 待完成

- Lua 适配层已完整实现，但本机没有 Lua 5.4 源码或库：仅用与 Lua 5.4 API 一致的
  桩头做过编译检查，尚未在真实库上链接与运行。WASM 已在真实 WAMR 上运行。
  构建选项 `PIME_BUILD_WASM` / `PIME_BUILD_LUA` 在缺少依赖时会明确报错，
  不会静默降级。
- 各平台宿主桥接（TSF、InputMethodKit、JNI、Node-API、IBus/Fcitx5）按
  `docs/structure.md` 属于宿主仓库或 `examples/hosts/`，当前只提供可移植的
  控制台最小宿主。

## 真实 WAMR 联调中修复的缺陷

1. **host import 签名格式**：WAMR 的 `NativeSymbol.signature` 是
   `(params)ret`（如 `(*i*i*)i`），此前用的是 `wasm_export.h` 注释里的
   `i(**i*i*)` 简写，`wasm_runtime_register_natives` 直接报签名不匹配。
2. **能力上下文生命周期**：`Core::instantiate` 先把 `ChainItem` 移入链，再把
   `&item.caps` 交给实例；指针落在一个已移动的栈对象上，资产请求读到空指针。
   改为先 `push_back`，再对 `chain.back()` 建实例（链是 `deque`，元素地址稳定）。
3. **YAML 流式集合**：清单里的多行 `platforms: [ ... ]` 和设置项
   `- { key: ... }` 无法解析。`preprocess` 现在会折叠跨行的流式集合，
   `split_key_value` 不再把以 `{` / `[` 开头的整值当成 `key: value`。
4. 插件模块必须链接成自包含模块（`-Wl,--allow-undefined`，不使用 `-shared`），
   否则 `__stack_pointer` 被当成 core 需提供的导入。这属于插件仓库工具链，
   记录在此便于对照。

## 设计取舍

- 插件链用 `std::deque` 保存 `ChainItem`，保证 `Manifest*` 在代生命周期内稳定。
- 异步事件（timer/net/ml）无 session 字段，按插件 alias 记录最近会话进行路由。
- 上下文缓存按会话隔离，会话销毁即失效；句柄代际由 PHL 统一校验。
- 包格式为目录（非压缩包），与签名负载的 `path\0size\0sha256` 列表一致。
- `pimeabi` 以 `schema/abi.txt` 为基线，公共头或结构布局变化必须显式更新。

## Lua 插件实机运行与云端 ASR 能力（2026-11-22）

Android 宿主把 Lua 5.4.8、curl（含 `curl_ws`）、zlib、mbedTLS 静态链入后，
Lua 适配层第一次在真实运行时上跑通，并按「ASR 官方插件」需要补齐了能力：

- **宿主注入的依赖**：`PIME_LUA_TARGET`、`PIME_CURL_TARGET`（自动启用
  `PIME_HAVE_CURL_WS`）、`PIME_ZLIB_TARGET`、`PIME_MBEDTLS_TARGET` 四个导入目标，
  未提供时仍走原来的 `find_package` 路径；net/zlib/crypto 只有一份实现。
- **JSON**：新增 `src/codec/json.cpp`，提供 `pime.json.encode/decode`；数字、
  布尔、空值、数组、对象与 Lua table 一一对应，非法输入返回 `nil, 错误名`。
- **WebSocket**：`NetService::open` 支持 `ws` / `wss` / `sse`，`send` 增加
  `binary` 参数，Lua 侧暴露 `send_text` / `send_binary`；连接带心跳与自动重连，
  服务端帧以 `net.data` 事件回到 owner 线程。明文 `ws://` 由
  `PIME_FLAG_ALLOW_INSECURE` + `net.insecure` 双重放行。
- **压缩**：`pime.compress.gzip/gunzip`（zlib，gzip 头 `windowBits 15+16`），
  新能力名 `compress.gzip` 已加入清单白名单。
- **Crypto**：OpenSSL 缺失时用 mbedTLS 提供 digest/mac，Tencent 的
  HMAC-SHA1 签名在 Android 与桌面上行为一致。
- **Lua 缺陷修复**：`pime.log` 是可调用表（`__call`），此前的实现把表本身当成
  level，日志会记成 `tag="error"`、级别 INFO；现在按有无 level 参数分别取下标。
- **运行时配置**：`ConfigSnapshot::for_plugin` 的 settings 是平铺的，只有 init 的
  `pime_config` 才嵌套在 `settings` 下；`sdk/lua/pime.lua` 已写明这一点，并补齐
  `net` 二进制帧、`audio.capture_*`、`compress`、`json`、线程与 emit 的语义。

## 资产零拷贝 map（WASM）

- `asset.map` 在 WASM 运行时不再退化成分块读取：core 用
  `wasm_runtime_module_malloc` 在 guest 线性内存里分配整块区域，经
  `wasm_runtime_addr_app_to_native` 拿到 host 指针后用 `read_file_range`
  直接把文件读进去，响应里返回 guest 地址（`ptr`）。插件把它当只读指针。
- native/Lua 的 `map` 仍返回 host 指针（`ptr` = 进程地址）。
- `Asset` 改为懒加载：`open` 只记路径与 `file_size`，`map` 时才读盘，host 不再
  常驻整份文件拷贝；新增 `AssetService::stream` + `platform::read_file_range`。
- WASM 实例线性内存堆按 manifest `limits.memory_mb` 分配（下限 8 MB）；此前固定
  8 MB，WAMR 不会为 `module_malloc` 自动扩容，大资产会失败。

## 设置数据结构公开 ABI（2026-12）

- 背景：用户提出「插件就是一切」，要求把设置数据结构在 core 统一定义并作为公开 ABI 暴露，宿主不再重复 schema、不再自行解 CBOR。环境：Windows + MSVC（pime-win）与 MinGW（pime-core）。
- 设计：新增 `include/pime/settings.h`（`pime_setting_desc` + `pime_setting_value` + type/scope/apply 枚举）。core 内部仍用 `codec::SettingSpec` / `cap::ConfigSnapshot`，在 `SettingCatalog` 边界一次性转成公开描述符；`$core` 内建设置（外观 / 引擎 / 会话）与插件声明设置共用同一模型。`apply` 如实区分 GENERATION（冻结，改值=重建代）/ IMMEDIATE（立即生效）/ SESSION（每会话读取）。
- API：`pime_core_setting_catalog` / `pime_core_setting_desc` / `pime_core_setting_value_get|set` / `pime_session_setting_value_get` / `pime_manifest_settings`（无 core 实例）。
- ABI：纯追加，`schema/abi.txt` 重生成，minor 1.0 → 1.1；`pimeabi check` 通过。
- 宿主：pime-win `chain_file.cpp` 改用 `pime_manifest_settings`，删除 `ReadManifestSetting` / schema CBOR 解码；`PluginSettingSpec` 由描述符填充，设置窗口逻辑不变。
- 验证：core 单测 22 项通过（含新增 settings 测试）；pime-win MSVC 全量构建通过，`--keys nihao` → 你好。
