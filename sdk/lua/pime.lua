--- pime Lua plugin SDK (Lua 5.4).
--- Host functions are injected by the core; this file documents and type-stubs
--- them for editors and for the conformance linter. Byte data crosses the
--- boundary as Lua strings; CBOR tables map one-to-one to Lua tables.
---
--- Lifecycle the core calls:
---   pime.init(config) -> nil | nil, err        config = { settings, assets, abi }
---   pime.process(input) -> output              input = { event, config, session, ... }
---   pime.on_event(event) -> output
---   pime.shutdown()
--- `input.config` is the generation snapshot with the plugin's settings laid
--- out flat (the same keys as the manifest `settings:` list, plus `snapshot`).
--- Voice turns arrive as event = { type = "voice", action = 0 start | 1 stop | 2 cancel }.

local pime = {}

pime.VERSION = "1.0"

--- Logging ----------------------------------------------------------------
--- pime.log(level, tag, msg) with level in {"debug","info","warn","error"}.
--- The log table itself is callable (__call), so both forms work:
---   pime.log("warn", "asr", "reconnecting")
---   pime.log.warn("asr", "reconnecting")
pime.log = setmetatable({}, { __call = function(_, level, tag, msg) end })
pime.log.debug = function(tag, msg) end
pime.log.info = function(tag, msg) end
pime.log.warn = function(tag, msg) end
pime.log.error = function(tag, msg) end

--- Workspace (shared inside one generation) --------------------------------
pime.workspace = {
    set = function(key, value) end,
    get = function(key) end,
}

--- Store (per-plugin namespace) -------------------------------------------
pime.store = {
    set = function(key, value) end,
    get = function(key) end,
    delete = function(key) end,
    batch = function(ops) end,
    scan = function(prefix, limit) end, -- iterator
    quota = function() end,             -- used, limit
    flush = function() end,
}

--- Assets -----------------------------------------------------------------
pime.asset = {
    open = function(name) end,
    size = function(handle) end,
    read = function(handle, offset, len) end,
    map = function(handle, offset, len) end,
    close = function(handle) end,
}

--- Config -----------------------------------------------------------------
pime.config = {
    get = function(key) end,
    list = function(prefix) end,
    snapshot = function() end,
}

--- Time / random / timer --------------------------------------------------
pime.time = {
    monotonic_ms = function() end,
    wall_ms = function() end,
    timezone_offset = function() end,
}
pime.random = {
    bytes = function(n) end,
}
pime.timer = {
    after = function(delay_ms, id) end,
    every = function(period_ms, id) end,
    cancel = function(handle) end,
}

--- Capabilities -----------------------------------------------------------
pime.caps = {
    has = function(capability) end,
    list = function() end,
}

--- Threads ----------------------------------------------------------------
--- create(desc) -> tid, err; desc = { name, entry, priority, stack_kb }.
--- `entry` is the global function the new thread starts in; it receives the tid
--- as its argument and owns a fresh lua_State. post(tid, msg, timeout_ms);
--- recv(tid, timeout_ms) -> msg | nil on timeout. close() asks for exit,
--- join() waits for it. Queued messages are CBOR maps or strings.
pime.thread = {
    create = function(desc) end,
    post = function(tid, message, timeout_ms) end,
    recv = function(tid, timeout_ms) end,
    park = function(tid, timeout_ms) end,
    unpark = function(tid) end,
    close = function(tid) end,
    join = function(tid, timeout_ms) end,
    info = function(tid) end,
}
--- emit(session_id, output) posts an output (commands, candidates) from any
--- thread; the owner thread's pump applies it to that session.
pime.emit = function(session_id, output) end

--- Contexts, channels, sync, shared memory --------------------------------
pime.ctx = {
    acquire = function(name, kind, generation, options) end,
    release = function(handle) end,
    pin = function(handle, pinned) end,
    drop = function(name, kind) end,
    info = function(name, kind) end,
    call = function(handle, method, input) end,
}
pime.channel = {
    create = function(capacity) end,
    send = function(handle, message, timeout_ms) end,
    recv = function(handle, timeout_ms) end,
    close = function(handle, mode) end,
}
pime.sync = {
    mutex = function(options) end,
    condvar = function() end,
}
pime.shm = {
    create = function(bytes) end,
    open = function(handle) end,
}

--- Audio ------------------------------------------------------------------
--- capture_start({rate, channels, format}) -> true | nil, err opens the host
--- capture ring; capture_read({timeout_ms}) -> { data, ts_ms } pulls the next
--- PCM chunk as a byte string; capture_stop() closes it. The host feeds the
--- ring while the user holds the voice key.
pime.audio = {
    capture = function(format) end,
    capture_start = function(format) end,
    capture_stop = function() end,
    capture_read = function(options) end,
    play = function(format) end,
    playback_start = function(format) end,
    playback_stop = function() end,
    playback_write = function(data) end,
    pcm = { convert = function(frame, from, to) end },
    opus = {
        encode = function(pcm, options) end,
        decode = function(packet, options) end,
    },
}

--- ML ---------------------------------------------------------------------
pime.ml = {
    load = function(model_id, options) end,
    run = function(session, tensor) end,
    run_async = function(session, tensor) end,
    cancel = function(job) end,
    free = function(session) end,
}

--- Crypto -----------------------------------------------------------------
pime.crypto = {
    digest = function(alg, data) end,
    mac = function(alg, key, data) end,
    cipher = function(alg, key, iv, aad, plaintext) end,
    sign = function(key, alg, data) end,
    verify = function(public_key, alg, data, signature) end,
    kdf = function(alg, key, salt, info, length) end,
    x509_verify = function(cert, ca) end,
    random = function(n) end,
    key_import = function(format, data) end,
    key_destroy = function(handle) end,
}

--- Net --------------------------------------------------------------------
--- open(proto, url, options) -> id | nil, err; proto is "ws" / "wss" / "sse"
--- and selects the capability checked against the manifest. The transport lives
--- in the core (curl / libwebsockets); hosts only supply the HAL sink.
--- options: { headers = {..}, heartbeat_ms, insecure }. Server events arrive
--- in pime.on_event as { type = "net.data" | "net.open" | "net.close", ... }.
pime.net = {
    request = function(request) end,
    result = function(id) end,
    open = function(protocol, url, options) end,
    send = function(handle, data, options) end,
    send_text = function(handle, text) end,
    send_binary = function(handle, bytes) end,
    close = function(handle) end,
}

--- Compression / JSON -----------------------------------------------------
--- Both return a byte string, or nil + error name on failure.
pime.compress = {
    gzip = function(data) end,
    gunzip = function(data) end,
}
pime.json = {
    encode = function(value) end,
    decode = function(text) end,
}

return pime
