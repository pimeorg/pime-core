# TASK

## 本轮：内核与运行时极限低延迟优化（2026-12-27）

环境：Windows 11 / MinGW Release + MSVC Ninja / WAMR + Lua 5.4。
需求：用户反馈项目延迟过高，要求极限优化内核及其插件链路使其几乎无性能损失，同时严格遵守公共 ABI 不变、插件隔离与零业务侵入原则。

- [x] `Workspace` 原始 CBOR 键值缓存（`set_raw` 跳过未变更写回，`encode_snapshot` 小键置前、大数组置尾零重编码扁平拼接）
- [x] `Store` 增量字节配额统计、`lower_bound` 有序前缀扫描与 `save_locked` 直接 CBOR 序列化
- [x] `Core` 零拷贝 `process_view()`、`workspace` 置根帧末位、`Session::state_wire` 原始 CBOR 透传、`ingest_output_raw()` 零堆分配提取、复用帧缓冲
- [x] `HostBridge` / `WasmInstance` / `LuaInstance` 直通快速路径（`time_query`、`store_*_direct`、缓存 `native_mem_base_`、Lua 注册表引用缓存与 `workspace`/`context`/`config` 惰性元表解码）
- [x] `PackageManager` 哈希缓存改为代激活/析构统一落盘（避免启动扫描 21 次写盘）
- [x] 验证：`include/pime/` 零变更、`pime_tests` 全部通过、9,009 次插件调用内核总开销降至 ~51 ms（~5.7 μs/次）

## 本轮：插件动态内存（2026-12-05）

环境：Windows 11 / pime-win。用户要求插件自管理内存：core 提供分配 API，
插件按需申请/释放，不再由宿主预分配固定 WASM 堆。

- [x] WASM 实例以 `heap_size=0` 启动，线性内存只含模块静态页
- [x] per-instance growable allocator：按 `memory_mb` 上限调用
      `wasm_runtime_enlarge_memory`，输入/输出帧和 asset.map 都走它
- [x] 新增 host API `pime_host_alloc(size, align)` / `pime_host_free(offset)`
      与 SDK 包装 `pimeplug::mem_alloc/free`
- [x] WAMR 构建关闭 shrink / 打开 multi-module，避免把 max pages 固定为 1
- [x] 真实引擎 21 插件链 private commit 287 MB → 48.7 MB，候选输出不变

## 本轮：asset.read 按范围读取（2026-12-05）

环境：Windows 11 / pime-win + pime-public-plugin。全量拼音词表改为按需读取后，
`asset.read` 仍会首次把整个 45 MB 文件读进 host 缓存，抵消插件的内存优化。

- [x] `AssetService::read` 未 map 的资产直接 `read_file_range(offset, len)`，
      不再 materialize 全文件；已 map 的资产仍从内存副本读取
- [x] `map` 保持整块加载语义，供需要零拷贝指针的插件使用
- [x] core 测试通过；宿主 headless 探针确认 47 MB 词表不再常驻 host

- [x] 公共 C ABI：`include/pime/`（abi / hal / core / plugin / backend / version）
- [x] util：状态、SemVer、base64、SHA-256、UTF-8、字符串
- [x] codec：CBOR（确定长度 + canonical）、YAML 子集、清单、包、签名结构
- [x] phl：缓冲池、上下文缓存、channel、mutex/condvar、shared_buffer、插件线程
- [x] platform：文件、动态库、时间、随机、目录（Windows / POSIX）
- [x] capabilities：net、crypto、audio、ml、store、asset、config、workspace、log、metric、time、timer、caps、permission
- [x] host：包管理（扫描/验签/安装）、native 运行时（vtable + host 回调）
- [x] core：会话、插件链、代构建/激活/退休、命令分发、异步事件、host bridge
- [x] hal：全部 `pime_*` 导出、参数校验、sink 分发、异常拦截
- [x] tools：pimepack / pimelint / pimeabi / pimebench
- [x] SDK：native 头、WASM 头、Lua 桩、PimePlugin.cmake
- [x] schema：manifest JSON Schema、event/command/host CDDL、ABI 基线
- [x] tests：CBOR、清单、签名、ABI 布局、句柄代际、池化缓冲、插件链（21 项）
- [x] 构建：CMake + Presets，六平台源码布局，可选第三方能力
- [x] host/wasm：WAMR 运行时适配（`PIME_BUILD_WASM`）
- [x] host/lua：Lua 5.4 运行时适配（`PIME_BUILD_LUA`）
- [x] examples：参考插件与最小宿主
- [x] README / LICENSE / PROGRESS / CI / 代码风格配置
- [x] 真实 WAMR 2.4.1 联调：五插件链在宿主上加载、build/activate、`nihao` → `你好`
- [x] Lua 5.4.8 + curl-ws + zlib + mbedTLS 静态链入（Android 宿主导入目标）
- [x] `pime.json` / `pime.compress` / WS 二进制帧 / `audio.capture_*`
- [x] 云端 ASR Lua 插件（火山 bigmodel_async、腾讯 V2、阿里百炼 FunASR）实机跑通

## 设置数据结构 ABI（公开、统一模型）

- [x] `include/pime/settings.h`：`pime_setting_type/scope/apply` 枚举、`pime_setting_value`、`pime_setting_desc`
- [x] core 内建设置目录 `$core`（theme / candidate_* / chain / prefetch_budget / candidate_budget / 会话 page_size）
- [x] `SettingCatalog`：manifest `SettingSpec → pime_setting_desc` 单一转换；每代冻结插件设置
- [x] 公开 API：catalog / desc / value_get / value_set / session_get / `pime_manifest_settings`
- [x] ABI 只追加：`pimeabi dump` 重生成 `schema/abi.txt`，minor 1.0 → 1.1
- [x] 单测：描述符字段、生效值、内建 set 往返、插件 set=UNSUPPORTED、bare manifest
- [x] 宿主 pime-win 迁移：`chain_file` 改用 `pime_manifest_settings`，删除 schema CBOR 解码
