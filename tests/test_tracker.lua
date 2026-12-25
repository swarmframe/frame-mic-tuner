local managers, stores, timers = {}, {}, {}
local now, ready = 0
local settings = {
  ["frame-mic.echo-cancel"] = true,
  ["frame-mic.auto-gain"] = false,
  ["frame-mic.noise-mode"] = 1,
  ["frame-mic.noise-deferred"] = 0,
}
function Interest (value) return value end
Constraint, EventInterest = Interest, Interest
local hooks = {}
function SimpleEventHook (hook) return { register = function () hooks[hook.name] = hook.execute end } end
package.preload["linking-utils"] = function ()
  return { unwrap_select_target_event = function (_, event)
    return nil, event.om, event, event.props, event.flags, event.target
  end }
end
Feature = { Proxy = { BOUND = 1 }, Metadata = { DATA = 1 << 16 } }
Features = { PipewireObject = { MINIMAL = 1 | (1 << 4) } }
local messages = {}
local function log (message) messages[#messages + 1] = message end
Log = { warning = log, notice = log }
local function logged (needle, expected)
  local count = 0
  for _, message in ipairs (messages) do
    if message:find (needle, 1, true) then count = count + 1 end
  end
  assert (count == expected, ("%s: expected %d events, got %d"):format (needle, expected, count))
end
function ObjectManager ()
  local manager = { objects = {}, callbacks = {} }
  function manager:connect (signal, cb) self.callbacks[signal] = cb end
  function manager:activate () self.callbacks.installed () end
  function manager:lookup (interest)
    local key, _, value = table.unpack (interest[1])
    for object in self:iterate () do
      if object.properties[key] == value then return object end
    end
  end
  function manager:iterate () return coroutine.wrap (function ()
    for _, object in pairs (self.objects) do coroutine.yield (object) end
  end) end
  function manager:add (id, object)
    function object:get_active_features () return self.features or -1 end
    self.objects[id] = object
    if self.callbacks["object-added"] then self.callbacks["object-added"] (self, object) end
    if self.callbacks["objects-changed"] then self.callbacks["objects-changed"] (self) end
  end
  function manager:remove (id)
    local object = self.objects[id]
    self.objects[id] = nil
    if object and object["global-properties"] then
      object["global-properties"] = setmetatable ({}, { __index = function () error ("read removed properties") end })
    end
    if self.callbacks["object-removed"] then self.callbacks["object-removed"] (self, object) end
    if self.callbacks["objects-changed"] then self.callbacks["objects-changed"] (self) end
  end
  managers[#managers + 1] = manager
  return manager
end
local settings_changed
local function set (key, value)
  settings[key] = value
  settings_changed (nil, key)
end
Settings = {
  get_int = function (key) return settings[key] or 0 end,
  get_boolean = function (key) return settings[key] or false end,
  subscribe = function (_, callback) settings_changed = callback; return 1 end,
  set = set,
  reset = function (key) set (key, 0) end,
}
Core = {
  sync = function (cb) cb () end,
  update_properties = function (props) ready = props["frame-mic.tracker-ready"] end,
  timeout_add = function (period, cb) timers[cb] = { next = now + period, period = period } end,
}
Json = {
  Int = function (value) return value end,
  Raw = function (value)
    return {
      is_array = function () return value:match ("^%[.*%]$") ~= nil end,
      parse = function ()
        if not value:match ("^%[.*%]$") then return { name = value } end
        local entries = {}
        for entry in value:gmatch ('"([^"]*)"') do entries[#entries + 1] = entry end
        return entries
      end,
    }
  end,
  Array = function (entries)
    return { to_string = function ()
      local values = {}
      for _, entry in ipairs (entries) do values[#values + 1] = '"' .. entry .. '"' end
      return "[" .. table.concat (values, ",") .. "]"
    end }
  end,
}
local function advance (time)
  for _ = 250, time, 250 do
    now = now + 250
    for cb, timer in pairs (timers) do
      if timer.next == now then
        if cb () then timer.next = now + timer.period else timers[cb] = nil end
      end
    end
  end
end

dofile (arg[1])
local filters, audio, links, metadata, streams = table.unpack (managers)
local function add_metadata (name)
  local values = {}
  stores[name] = values
  metadata:add (name, {
    properties = { ["metadata.name"] = name },
    ["global-properties"] = { ["metadata.name"] = name },
    find = function (_, id, key) return values[id] and values[id][key] end,
    set = function (_, id, key, _, value)
      values[id] = values[id] or {}
      values[id][key] = value
    end,
  })
end
local ids, next_id = {}, 0
local function add_node (name, class, group, is_filter, target)
  next_id = next_id + 1
  ids[name] = tostring(next_id)
  local node = {
    properties = { ["object.id"] = ids[name], ["node.name"] = name, ["media.class"] = class,
      ["node.link-group"] = group, ["target.object"] = target,
      ["steamos.mic_filter"] = is_filter and "true" or nil },
    connect = function (self, signal, callback) self[signal] = callback end,
    get_state = function (self) return self.state or "running" end,
    get_n_input_ports = function (self) return self.inputs or 1 end,
    get_n_output_ports = function (self) return self.outputs or 1 end,
  }
  audio:add (ids[name], node)
  if is_filter then filters:add (ids[name], node) end
  if class == "Stream/Input/Audio" then streams:add (ids[name], node) end
end
local link_serial = 0
local function link (from, to, state, key, output_port, input_port)
  link_serial = link_serial + 1
  links:add (key or to, { ["global-properties"] = { ["link.input.node"] = ids[to], ["link.output.node"] = ids[from],
    ["link.input.port"] = input_port, ["link.output.port"] = output_port,
    ["object.serial"] = tostring (link_serial) },
    state = state or "active" })
end
local function enabled (name)
  local properties = stores.filters[ids[name]]
  return properties and properties["filter.smart.disabled"] == "false"
end
local raw = "alsa_input.platform-sound.HiFi__Mic__source"
local mic = "alsa_loopback_device." .. raw
local loopback = "alsa_loopback_stream." .. raw
add_metadata ("default")
stores.default[0] = { ["default.audio.source"] = mic }
add_metadata ("filters")
add_node (raw, "Audio/Source")
add_node (mic, "Audio/Source", "loop")
add_node (loopback, "Audio/Sink", "loop")
add_node ("recorder", "Stream/Input/Audio", nil, false, mic)
for _, name in ipairs ({ "echo_cancel_source", "echo_cancel_fallback_source", "eq_source", "ns_source" }) do
  add_node (name, "Audio/Source", nil, true)
end
add_node ("echo_cancel_sink", "Audio/Sink", nil, true)
add_node ("speaker", "Audio/Sink")
add_node ("frame_mic_ec_source", "Audio/Source", "ec", true)
add_node ("frame_mic_ec_sink", "Audio/Sink", "ec", true)
add_node ("frame_mic_ec_capture", "Audio/Sink", "ec")
add_node ("frame_mic_ec_filter_chain_playback", "Audio/Source", "ec")
assert (ready == "true" and not enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source"),
    "tracker initialization should not require a live recorder or treat an unlinked stream as Frame capture")
link (raw, "frame_mic_ec_capture")
link ("frame_mic_ec_source", loopback)
link (mic, "recorder")
link ("frame_mic_ec_filter_chain_playback", "speaker")
add_node ("idle-default", "Stream/Input/Audio")
audio.objects[ids["idle-default"]].state = "suspended"
add_node ("idle-targeted", "Stream/Input/Audio", nil, false, mic)
audio.objects[ids["idle-targeted"]].state = "suspended"
advance (250)
assert (enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source"),
    "the actual Frame recording should enable the selected echo canceller")
advance (2000)
assert (enabled ("frame_mic_ec_source") and enabled ("eq_source"), "idle streams must not trigger filter fallback")
logged ("event=tracker.ready", 1)
logged ("event=route.observed recorders=1", 1)
for _, name in ipairs ({ "idle-default", "idle-targeted" }) do
  streams:remove (ids[name])
  audio:remove (ids[name])
end

local departing = audio.objects[ids.frame_mic_ec_sink]
departing.features = 0
departing.properties = setmetatable ({}, { __index = function () error ("read a removed proxy") end })
audio:remove (ids.frame_mic_ec_sink)
filters:remove (ids.frame_mic_ec_sink)
assert (not enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source") and not enabled ("echo_cancel_sink"),
    "missing EC sink must keep AGC off")
add_node ("frame_mic_ec_sink", "Audio/Sink", "ec", true)
assert (not enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source") and not enabled ("echo_cancel_sink"),
    "restoring the EC node must not relink the recorder already bypassing EC")
links:remove ("recorder")
audio:remove (ids.recorder)
streams:remove (ids.recorder)
add_node ("recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "recorder")
assert (enabled ("frame_mic_ec_source"), "a new capture can use the recovered EC pair")
links:remove ("speaker")
advance (1000)
assert (not enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source") and not enabled ("echo_cancel_sink"),
    "missing reference link must keep AGC off")
logged ("ec_reference_linked=false", 1)
link (raw, loopback)
advance (250)
logged ("ec_fallback=link_failed", 1)

add_node ("frame_mic_xiphrnn_source", "Audio/Source", "ns", true)
add_node ("frame_mic_xiphrnn_capture", "Audio/Sink", "ns")
set ("frame-mic.noise-trial", 5)
assert (enabled ("frame_mic_xiphrnn_source") and settings["frame-mic.noise-mode"] == 1)
advance (1500)
assert (not enabled ("frame_mic_xiphrnn_source") and not enabled ("ns_source"))
assert (settings["frame-mic.noise-trial"] == 0 and settings["frame-mic.noise-mode"] == 1)

add_node ("frame_mic_fft_v2_source", "Audio/Source", "fft", true)
add_node ("frame_mic_fft_v2_capture", "Audio/Sink", "fft")
set ("frame-mic.noise-mode", 4)
assert (enabled ("frame_mic_fft_v2_source") and not enabled ("ns_source"))
audio:remove (ids.frame_mic_fft_v2_capture)
assert (enabled ("ns_source") and settings["frame-mic.noise-mode"] == 4)
add_node ("frame_mic_fft_v2_capture", "Audio/Sink", "fft")
assert (enabled ("frame_mic_fft_v2_source") and not enabled ("ns_source"),
    "the recovered filter should take over without closing the recorder")
links:remove ("recorder")
audio:remove (ids.recorder)
streams:remove (ids.recorder)
add_node ("recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "recorder")

add_node ("frame_mic_fft_v3_source", "Audio/Source", "fft", true)
add_node ("frame_mic_fft_v3_capture", "Audio/Sink", "fft")
assert (enabled ("frame_mic_fft_v2_source") and not enabled ("frame_mic_fft_v3_source"))
link (raw, "frame_mic_fft_v2_capture")
link ("frame_mic_fft_v2_source", loopback)
set ("frame-mic.noise-trial", 6)
assert (enabled ("frame_mic_fft_v3_source") and not enabled ("frame_mic_fft_v2_source") and
    not enabled ("frame_mic_xiphrnn_source") and not enabled ("ns_source"),
    "a compatibility trial should switch while the recorder remains open")
assert (settings["frame-mic.noise-mode"] == 4 and settings["frame-mic.noise-deferred"] == 0)
advance (1500)
assert (settings["frame-mic.noise-trial"] == 0 and settings["frame-mic.noise-deferred"] == 0)
assert (enabled ("frame_mic_fft_v2_source"))
set ("frame-mic.noise-trial", 6)
link (raw, "frame_mic_fft_v3_capture")
link ("frame_mic_fft_v3_source", loopback)
set ("frame-mic.noise-mode", 6)
set ("frame-mic.noise-trial", 0)
advance (250)
assert (enabled ("frame_mic_fft_v3_source") and settings["frame-mic.noise-deferred"] == 0)
set ("frame-mic.noise-mode", 1)
assert (not enabled ("frame_mic_fft_v3_source") and settings["frame-mic.noise-deferred"] == 0)
set ("frame-mic.noise-mode", 6)
assert (enabled ("frame_mic_fft_v3_source") and settings["frame-mic.noise-deferred"] == 0)
audio:remove (ids.frame_mic_fft_v3_capture)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v3_source") and settings["frame-mic.noise-mode"] == 6)
set ("frame-mic.noise-mode", 4)
assert (enabled ("frame_mic_fft_v2_source") and not enabled ("ns_source") and settings["frame-mic.noise-deferred"] == 0)
links:remove ("recorder")
audio:remove (ids.recorder)
streams:remove (ids.recorder)
assert (settings["frame-mic.noise-deferred"] == 0)
add_node ("recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "recorder")
link (raw, loopback)
advance (250)
assert (enabled ("frame_mic_fft_v2_source") and not enabled ("ns_source"))

links:remove (loopback)
advance (2000)
assert (not enabled ("echo_cancel_source") and not enabled ("eq_source") and not enabled ("ns_source"),
    "a failed native relink should bypass")
advance (2500)
logged ("event=route.bypassed", 1)
logged ("event=route.unverified", 1)
link (raw, loopback)
advance (1000)
assert (not enabled ("frame_mic_ec_source") and not enabled ("frame_mic_fft_v2_source") and not enabled ("eq_source"),
    "a working bypass should not be replaced during capture")
audio.objects[ids.recorder].state = "suspended"
link (mic, "recorder", "paused")
advance (250)
audio.objects[ids.recorder].state = "running"
link (mic, "recorder")
advance (2000)
assert (not enabled ("echo_cancel_source") and not enabled ("eq_source"), "a paused recorder should keep its bypass")

add_node ("second-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "second-recorder")
advance (1000)
assert (not enabled ("frame_mic_ec_source") and not enabled ("frame_mic_fft_v2_source"),
    "a new recorder should not replace the shared bypass while someone else is recording")
set ("frame-mic.echo-cancel", false)
set ("frame-mic.echo-cancel", true)
assert (enabled ("frame_mic_ec_source") and enabled ("eq_source"), "changing the requested filters should allow another retry")

links:remove ("recorder")
streams:remove (ids.recorder)
audio:remove (ids.recorder)
links:remove ("second-recorder")
streams:remove (ids["second-recorder"])
audio:remove (ids["second-recorder"])
add_node ("external-mic", "Audio/Source")
add_node ("external-recorder", "Stream/Input/Audio", nil, false, "external-mic")
link ("external-mic", "external-recorder")
local previous_messages = #messages
advance (2000)
assert (#messages == previous_messages, "a recorder outside the built-in path must not produce route evidence")
assert (not enabled ("eq_source") and not enabled ("echo_cancel_sink"),
    "a USB-only recorder must not activate either side of the built-in filter chain")

links:remove ("external-recorder")
streams:remove (ids["external-recorder"])
audio:remove (ids["external-recorder"])
streams.callbacks["objects-changed"] ()
set ("frame-mic.echo-cancel", false)
set ("frame-mic.noise-mode", 1)
stores.default[0]["default.audio.source"] = "external-mic"
add_node ("retry-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "retry-recorder")
link (raw, loopback)
set ("frame-mic.noise-mode", 4)
advance (1000)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v2_source"), "a failed FFT route should fall back")
advance (1750)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v2_source"),
    "the fallback must stay in place during the retry backoff")
link (raw, "frame_mic_fft_v2_capture")
link ("frame_mic_fft_v2_source", loopback)
advance (1000)
assert (enabled ("frame_mic_fft_v2_source"), "the recovered filter should take over while the recorder stays open")
link (raw, loopback)
advance (3000)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v2_source"), "do not retry repeatedly on a broken route")
logged ("event=route.retry reason=noise_recovery", 1)


-- A stream explicitly using Frame still gets processing with an external default.
-- An intentionally raw recorder and another Frame recorder with a broken path
-- must not replace the healthy recorder's route.
local ORDER = "filter.smart.after"
local eq_order = stores.filters[ids.eq_source]
local original_order = '[ "system-order" ]'
stores.default[0]["default.audio.source"] = "external-mic"
eq_order[ORDER] = original_order
set ("frame-mic.noise-mode", 1)
assert (eq_order[ORDER] == original_order)
set ("frame-mic.noise-mode", 4)
assert (enabled ("frame_mic_fft_v2_source") and eq_order[ORDER]:find ("system-order", 1, true)
    and eq_order[ORDER]:find ("frame-mic-tuner-fft-v2", 1, true))
link (raw, "frame_mic_fft_v2_capture")
link ("frame_mic_fft_v2_source", loopback)
add_node ("direct-raw", "Stream/Input/Audio", nil, false, raw)
link (raw, "direct-raw")
add_node ("frame-without-upstream", "Stream/Input/Audio", nil, false, "eq_source")
link ("eq_source", "frame-without-upstream")
advance (1250)
assert (enabled ("frame_mic_fft_v2_source"), "keep the shared filter while a Frame recorder has a working chain")
logged ("capture_path=partial noise_in_path=partial", 1)

-- Ending Frame capture restores our order. A later external edit is preserved.
set ("frame-mic.noise-mode", 1)
assert (eq_order[ORDER] == original_order)
set ("frame-mic.noise-mode", 4)
local external_order = '[ "new-external-order" ]'
eq_order[ORDER] = external_order
links:remove ("retry-recorder")
streams:remove (ids["retry-recorder"])
audio:remove (ids["retry-recorder"])
links:remove ("frame-without-upstream")
streams:remove (ids["frame-without-upstream"])
audio:remove (ids["frame-without-upstream"])
advance (250)
assert (eq_order[ORDER] == external_order and not enabled ("frame_mic_fft_v2_source"))
set ("frame-mic.noise-mode", 1)
assert (eq_order[ORDER] == external_order, "idle writes must keep external metadata")

-- Connectivity is independent of whether the requested stock stages are in the path.
add_node ("stock-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "stock-recorder")
link (raw, loopback)
set ("frame-mic.echo-cancel", true)
set ("frame-mic.auto-gain", true)
set ("frame-mic.noise-mode", 2)
advance (1250)
assert (enabled ("ns_source") and enabled ("echo_cancel_source"),
    "a diagnostic-only observation must not turn off either filter")
assert (messages[#messages]:find ("noise_requested=2 noise_policy=2", 1, true)
    and messages[#messages]:find ("capture_path=linked noise_in_path=unverified echo_in_path=unverified", 1, true),
    "the current recording is connected while its stock stages are still unverified")

-- Keep processing a live Frame input during overlap, then ignore its old link
-- as soon as only the external input is active.
link ("external-mic", "stock-recorder", "active", "new-input")
advance (250)
assert (enabled ("ns_source") and enabled ("echo_cancel_source"), "an active Frame channel still needs processing")
stores.default[ids["stock-recorder"]] = { ["target.object"] = "external-mic" }
link (mic, "stock-recorder", "paused")
local before_switch_messages = #messages
advance (1250)
assert (not enabled ("eq_source") and not enabled ("ns_source") and not enabled ("echo_cancel_sink"),
    "an old Frame link must not keep the built-in filters active after switching inputs")
assert (#messages == before_switch_messages, "a paused Frame link must not trigger fallback on a live external input")

-- Sync replies for replaced metadata or obsolete graph generations cannot
-- publish readiness. The current generation can still publish it.
local replies = {}
Core.sync = function (cb) replies[#replies + 1] = cb end
metadata:remove ("filters")
assert (ready == "false", "losing filter metadata invalidates readiness")
add_metadata ("filters")
local old_reply = replies[#replies]
assert (old_reply and ready == "false")
metadata:remove ("filters")
old_reply ()
assert (ready == "false", "a removed metadata object cannot publish readiness")
add_metadata ("filters")
local earlier_reply = replies[#replies]
set ("frame-mic.noise-mode", 1)
assert (replies[#replies] ~= earlier_reply)
earlier_reply ()
assert (ready == "false", "an obsolete filter policy cannot publish readiness")
replies[#replies] ()
assert (ready == "true", "the current metadata and graph have been confirmed")

-- Prepare the entire passive capture route before the first microphone link.
audio.objects[ids.frame_mic_fft_v2_capture].properties["node.passive"] = "true"
add_node ("frame_mic_fft_v3_capture", "Audio/Sink", "fft")
audio.objects[ids.frame_mic_fft_v3_capture].properties["node.passive"] = "true"
add_node ("eq_capture", "Audio/Sink")
audio.objects[ids.eq_capture].properties["node.passive"] = "true"
add_node ("echo_cancel_capture", "Audio/Sink")
audio.objects[ids.echo_cancel_capture].properties["node.passive"] = "true"
audio.objects[ids.frame_mic_ec_capture].properties["node.passive"] = "true"
set ("frame-mic.noise-mode", 4)
assert (enabled ("frame_mic_fft_v2_source") and enabled ("eq_source") and enabled ("echo_cancel_source")
    and not enabled ("echo_cancel_sink"))
set ("frame-mic.noise-mode", 6)
assert (enabled ("frame_mic_fft_v3_source") and not enabled ("frame_mic_fft_v2_source"))
local ec_order = stores.filters[ids.echo_cancel_source][ORDER]
assert (ec_order and ec_order:find ("frame-mic-tuner-fft-v3", 1, true))
add_node ("new-frame-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "new-frame-recorder")
assert (enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_source") and enabled ("echo_cancel_sink")
    and stores.filters[ids.echo_cancel_source][ORDER] == ec_order,
    "starting capture should enable the playback reference without changing capture order")
links:remove ("new-frame-recorder")
audio:remove (ids["new-frame-recorder"])
streams:remove (ids["new-frame-recorder"])
assert (enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_source") and not enabled ("echo_cancel_sink")
    and stores.filters[ids.echo_cancel_source][ORDER] == ec_order,
    "closing capture should remove the playback reference and keep capture order")
set ("frame-mic.auto-gain", false)
assert (enabled ("frame_mic_fft_v3_source") and enabled ("frame_mic_ec_source") and not enabled ("frame_mic_ec_sink"))
set ("frame-mic.noise-mode", 1)
assert (not enabled ("frame_mic_fft_v3_source") and not enabled ("eq_source"))

-- A passive probe reports flow independently of the link state, including for silent input.
set ("frame-mic.auto-gain", true)
set ("frame-mic.noise-mode", 6)
local probe = "frame-mic-tuner-capture-health"
add_node (probe, "Stream/Input/Audio", nil, false, mic)
local probe_properties = audio.objects[ids[probe]].properties
probe_properties["node.virtual"] = "true"
probe_properties["frame-mic.capture-health"] = "stalled"
link (mic, probe)
link (raw, "frame_mic_fft_v3_capture")
link ("frame_mic_fft_v3_source", loopback)
advance (1000)
logged ("event=route.pcm_stalled", 0)

add_node ("long-lived-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "long-lived-recorder")
advance (500)
logged ("event=route.pcm_stalled action=bypass_echo", 1)
assert (enabled ("frame_mic_fft_v3_source") and not enabled ("echo_cancel_source"),
    "a graph with links but no PCM should drop echo before dropping noise suppression")
probe_properties["frame-mic.capture-health"] = "checking"
advance (1500)
assert (not enabled ("echo_cancel_source"), "continuous capture should keep the working route")

local function set_mute (muted)
  local node = audio.objects[ids[mic]]
  node.iterate_params = function ()
    return coroutine.wrap (function ()
      coroutine.yield ({ parse = function () return { properties = { mute = muted } } end })
    end)
  end
  hooks["frame-mic-loopback-mute"] ({ get_subject = function () return node end })
end
set_mute (true)
advance (500)
assert (enabled ("echo_cancel_sink"), "an observable microphone mute can recover a running capture")
logged ("event=route.retry reason=microphone_muted", 1)
probe_properties["frame-mic.capture-health"] = "stalled"
advance (500)
probe_properties["frame-mic.capture-health"] = "checking"
advance (1000)
assert (not enabled ("echo_cancel_source"), "a failed retry must not repeat while the same mute is held")
set_mute (false)

audio.objects[ids["long-lived-recorder"]].state = "suspended"
link (mic, "long-lived-recorder", "paused")
advance (250)
assert (not enabled ("echo_cancel_source"), "one paused check can be a transient relink")
advance (250)
assert (enabled ("echo_cancel_source") and not enabled ("echo_cancel_sink"),
    "a stable pause should restore the prepared echo path without destroying the recorder")
audio.objects[ids["long-lived-recorder"]].state = "running"
link (mic, "long-lived-recorder")
assert (enabled ("echo_cancel_sink") and enabled ("frame_mic_fft_v3_source"))

probe_properties["frame-mic.capture-health"] = "stalled"
advance (1000)
logged ("event=route.pcm_stalled action=bypass_filters", 1)
assert (not enabled ("frame_mic_fft_v3_source"), "if echo bypass still stalls, fall back to raw input")
advance (2000)
logged ("event=route.unverified reason=no_pcm_on_bypass", 1)

-- The warm consumer is present across unrelated app and capture lifetimes.
local function status () return stores.filters[0]["frame-mic.capture-status"] end
local function epoch () return stores.filters[0]["frame-mic.capture-epoch"] end
links:remove ("long-lived-recorder")
streams:remove (ids["long-lived-recorder"])
audio:remove (ids["long-lived-recorder"])
probe_properties["frame-mic.capture-health"] = "flowing"
probe_properties["frame-mic.capture-warm"] = "true"
stores.default[0]["default.audio.source"] = mic
set ("frame-mic.keep-warm", true)
assert (stores.filters[0]["frame-mic.capture-warm"] == "false",
    "leave the microphone on demand until the external filter host publishes its nodes")
assert (status () == "pending" and epoch () == "pending",
    "a missing host must not advertise that capture preparation is disabled")
add_node ("frame_mic_protected_silence", "Audio/Sink")
assert (stores.filters[0]["frame-mic.capture-warm"] == "true")
assert (enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_sink"))
local warm_order = stores.filters[ids.echo_cancel_source][ORDER]
for _ = 1, 3 do
  add_node ("quick-ptt", "Stream/Input/Audio", nil, false, mic)
  link (mic, "quick-ptt")
  assert (enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_sink"))
  links:remove ("quick-ptt")
  streams:remove (ids["quick-ptt"])
  audio:remove (ids["quick-ptt"])
  assert (enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_sink"))
  assert (stores.filters[ids.echo_cancel_source][ORDER] == warm_order)
end
local function select_source (source)
  stores.default[0]["default.audio.source"] = source
  hooks["frame-mic-defaults-changed"] ()
end
select_source ("external-mic")
assert (stores.filters[0]["frame-mic.capture-warm"] == "true" and enabled ("echo_cancel_sink"),
    "a temporary external input must not cool the built-in chain")
stores.default[0]["default.audio.sink"] = "bluez_output.example.1"
hooks["frame-mic-defaults-changed"] ()
assert (not enabled ("echo_cancel_sink") and enabled ("frame_mic_fft_v3_source"),
    "Bluetooth playback must work without the internal speaker reference")
stores.default[0]["default.audio.sink"] = nil
select_source (mic)
assert (stores.filters[0]["frame-mic.capture-warm"] == "true" and enabled ("echo_cancel_sink"))
local function probe_retry () return tonumber (stores.filters[0]["frame-mic.capture-probe-retry"]) or 0 end
audio:remove (ids.frame_mic_fft_v3_capture)
assert (stores.filters[0]["frame-mic.capture-warm"] == "true" and not enabled ("ns_source") and
    epoch () == "pending", "keep the device hot without selecting fallback during module registration")
add_node ("early-game", "Stream/Input/Audio", nil, false, mic)
assert (not hooks["frame-mic-admit-ready-capture"], "capture readiness must never gate game links")
link (mic, "early-game")
advance (1000)
assert (not enabled ("ns_source") and status () == "pending")
add_node ("frame_mic_fft_v3_capture", "Audio/Sink", "fft")
audio.objects[ids.frame_mic_fft_v3_capture].properties["node.passive"] = "true"
audio.objects[ids.echo_cancel_capture].properties["node.link-group"] = "stock-echo"
audio.objects[ids.echo_cancel_source].properties["node.link-group"] = "stock-echo"
link (raw, "echo_cancel_capture")
link ("echo_cancel_source", "frame_mic_fft_v3_capture")
assert (stores.filters[0]["frame-mic.capture-warm"] == "true" and enabled ("frame_mic_fft_v3_source"))
advance (250)
assert (epoch ():match ("^6/") and status () == "pending",
    "an active graph without PCM for its own epoch is not ready at startup")
probe_properties["frame-mic.capture-epoch"] = epoch ()
advance (250)
assert (status () == "ready")
links:remove ("early-game")
streams:remove (ids["early-game"])
audio:remove (ids["early-game"])
probe_properties["frame-mic.capture-health"] = "stalled"
advance (500)
logged ("event=route.pcm_stalled action=restart_probe", 1)
assert (probe_retry () == 1 and stores.filters[0]["frame-mic.capture-warm"] == "true"
    and enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_sink"),
    "replacing an idle probe must keep the warm request and shared filters enabled")
probe_properties["frame-mic.capture-health"] = "flowing"
set ("frame-mic.keep-warm", false)
assert (stores.filters[0]["frame-mic.capture-warm"] == "false" and not enabled ("echo_cancel_sink"))
set ("frame-mic.keep-warm", true)
add_node ("fault-test-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "fault-test-recorder")
probe_properties["frame-mic.capture-health"] = "stalled"
advance (500)
assert (probe_retry () == 2 and stores.filters[0]["frame-mic.capture-warm"] == "true"
    and enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_sink"),
    "replacing a stalled probe must keep the active game's filters")
logged ("event=route.pcm_stalled action=restart_probe", 2)
advance (2000)
assert (probe_retry () == 3 and enabled ("frame_mic_fft_v3_source") and enabled ("echo_cancel_sink"),
    "a probe that is still stalled can be retried without interrupting a game")
probe_properties["frame-mic.capture-health"] = "flowing"
links:remove ("fault-test-recorder")
streams:remove (ids["fault-test-recorder"])
audio:remove (ids["fault-test-recorder"])
audio:remove (ids[raw])
add_node (raw, "Audio/Source")
link (raw, "echo_cancel_capture")
assert (stores.filters[0]["frame-mic.capture-warm"] == "true",
    "a fresh physical mic node can start the warm route again")

-- Publish a new epoch only for the selected, linked route. A game opening
-- or closing its recorder on an already-warm source must keep that epoch.
set ("frame-mic.echo-cancel", false)
link (raw, "frame_mic_fft_v3_capture")
probe_properties["frame-mic.capture-warm"] = "true"
probe_properties["frame-mic.capture-health"] = "flowing"
advance (250)
local fft_epoch = epoch ()
assert (fft_epoch:match ("^6/"), "the FFT path should be published before the game opens capture")
probe_properties["frame-mic.capture-epoch"] = fft_epoch
advance (250)
assert (status () == "ready")
add_node ("ptt-epoch", "Stream/Input/Audio", nil, false, mic)
link (mic, "ptt-epoch")
advance (250)
assert (epoch () == fft_epoch and enabled ("frame_mic_fft_v3_source"))
assert (status () == "ready")
set ("frame-mic.echo-cancel", true)
assert (enabled ("echo_cancel_sink") and epoch () == "pending",
    "enabling echo must invalidate the previous route while the game holds capture")
set ("frame-mic.echo-cancel", false)
assert (not enabled ("echo_cancel_sink"), "disabling echo must not wait for the game to close")
set ("frame-mic.noise-mode", 2)
assert (settings["frame-mic.noise-deferred"] == 0 and enabled ("ns_source") and not enabled ("frame_mic_fft_v3_source"),
    "a warm compatibility route should switch without waiting for push-to-talk to close")
links:remove ("ptt-epoch")
streams:remove (ids["ptt-epoch"])
audio:remove (ids["ptt-epoch"])
link (raw, loopback)
advance (250)
assert (epoch () == "pending", "raw PCM cannot prove the stock RNN is in the route")
add_node ("ns_capture", "Stream/Input/Audio", "valve-ns")
audio.objects[ids.ns_capture].properties["node.virtual"] = "true"
audio.objects[ids.ns_source].properties["node.link-group"] = "valve-ns"
link (raw, "ns_capture")
link ("ns_source", loopback)
advance (250)
local stock_epoch = epoch ()
assert (stock_epoch:match ("^2/"), "the real RNN links should publish a stock epoch")
probe_properties["frame-mic.capture-epoch"] = stock_epoch
advance (250)
assert (status () == "ready")
link ("ns_source", loopback)
advance (250)
assert (epoch ():match ("^2/") and epoch () ~= stock_epoch, "replacement links need fresh PCM")
assert (status () == "pending", "PCM from the earlier epoch cannot reopen capture")
probe_properties["frame-mic.capture-epoch"] = epoch ()
advance (250)
assert (status () == "ready")

-- An unlinked warm client must time out and recover without a game opening.
local previous_probe_retry = probe_retry ()
links:remove (probe)
assert (status () == "pending", "a removed shared link revokes readiness before the next poll")
advance (5000)
assert (probe_retry () == previous_probe_retry + 1 and epoch () == "pending")
logged ("event=route.warm_timeout action=restart_probe", 1)
assert (stores.filters[0]["frame-mic.capture-warm"] == "true", "an idle probe fault must not turn off prewarming")
link (mic, probe)
advance (250)
assert (epoch ():match ("^2/"), "the next game should find the recovered route running")

add_node ("frame-mic-tuner-record", "Stream/Input/Audio", nil, false, mic)
audio.objects[ids["frame-mic-tuner-record"]].properties["frame-mic.voice-standby"] = "true"
link (mic, "frame-mic-tuner-record")
set ("frame-mic.noise-mode", 6)
assert (settings["frame-mic.noise-deferred"] == 0 and enabled ("frame_mic_fft_v3_source"),
    "the voice check's standby stream must not keep a noise mode change waiting")

audio:remove (ids.frame_mic_fft_v3_capture)
advance (4750)
assert (status () == "pending" and not enabled ("ns_source"), "missing modules must get their full startup time")
advance (250)
assert (status () == "pending" and enabled ("ns_source"), "a selected fallback still needs to be verified")
logged ("event=route.fallback reason=module_startup_timeout", 1)
link (raw, "ns_capture")
link ("ns_source", loopback)
advance (250)
assert (epoch ():match ("^2/") and status () == "pending")
probe_properties["frame-mic.capture-epoch"] = epoch ()
advance (250)
assert (status () == "fallback", "the fallback must deliver PCM before startup reports it usable")

add_node ("paused-game", "Stream/Input/Audio", nil, false, mic)
link (mic, "paused-game")
add_node ("frame_mic_fft_v3_capture", "Audio/Sink", "fft")
assert (enabled ("frame_mic_fft_v3_source") and not enabled ("ns_source"),
    "the preferred filter should return while the game still holds its stream")
link (raw, "frame_mic_fft_v3_capture")
link ("frame_mic_fft_v3_source", loopback)
audio.objects[ids["paused-game"]].state = "suspended"
link (mic, "paused-game", "paused")
set_mute (true)
advance (250)
probe_properties["frame-mic.capture-epoch"] = epoch ()
advance (250)
assert (status () == "ready" and enabled ("frame_mic_fft_v3_source"))
set_mute (false)
audio.objects[ids["paused-game"]].state = "running"
link (mic, "paused-game")
assert (status () == "ready" and enabled ("frame_mic_fft_v3_source"), "resuming must reuse the recovered route")
links:remove ("paused-game")
streams:remove (ids["paused-game"])
audio:remove (ids["paused-game"])
advance (2000)
link (raw, "frame_mic_fft_v3_capture")
link ("frame_mic_fft_v3_source", loopback)
advance (250)
assert (status () == "pending" and epoch ():match ("^6/") and not enabled ("ns_source"))
probe_properties["frame-mic.capture-epoch"] = epoch ()
advance (250)
assert (status () == "ready", "module registration must restore the preferred path before another recorder opens")

-- PCM from a raw route must not count as readiness for the built-in RNN.
-- If its links do not come up, verify an available denoiser before SteamVR.
add_node ("frame_mic_denoise_source", "Audio/Source", "legacy", true)
add_node ("frame_mic_denoise_capture", "Audio/Sink", "legacy")
set ("frame-mic.auto-gain", false)
set ("frame-mic.echo-cancel", true)
link ("frame_mic_ec_filter_chain_playback", "speaker")
link (raw, "frame_mic_ec_capture")
link ("frame_mic_ec_source", "frame_mic_denoise_capture")
set ("frame-mic.noise-mode", 2)
link (raw, loopback)
advance (4750)
assert (status () == "pending" and epoch () == "pending" and enabled ("ns_source"))
advance (250)
assert (enabled ("frame_mic_denoise_source") and not enabled ("ns_source"),
    "a broken stock RNN should use the available FFT fallback before raw capture")
assert (enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source"),
    "losing the RNN link must not discard the healthy no-gain echo canceller")
link ("frame_mic_denoise_source", loopback)
advance (250)
local backup_epoch = epoch ()
assert (backup_epoch:match ("^3/") and status () == "pending")
probe_properties["frame-mic.capture-epoch"] = backup_epoch
advance (250)
assert (status () == "fallback")
for _ = 1, 20 do
  add_node ("fallback-ptt", "Stream/Input/Audio", nil, false, mic)
  link (mic, "fallback-ptt")
  advance (250)
  assert (status () == "fallback" and epoch () == backup_epoch and enabled ("frame_mic_denoise_source"))
  links:remove ("fallback-ptt")
  streams:remove (ids["fallback-ptt"])
  audio:remove (ids["fallback-ptt"])
  advance (250)
  assert (status () == "fallback" and epoch () == backup_epoch)
end

links:remove ("frame_mic_ec_capture")
advance (750)
assert (enabled ("frame_mic_ec_source"), "allow short EC relinks")
advance (250)
assert (enabled ("frame_mic_denoise_source") and not enabled ("frame_mic_ec_source")
    and not enabled ("echo_cancel_source"), "a lost EC input must release the backup denoiser without AGC")
link (raw, "frame_mic_ec_capture")
set ("frame-mic.echo-cancel", false)
set ("frame-mic.auto-gain", true)
-- The stable filter owns noise-mode changes even when the game holds a
-- running or paused recorder. Its downstream links and warm epoch survive.
local live_capture, live_source = "frame_mic_live_noise_capture", "frame_mic_live_noise_source"
set ("frame-mic.noise-mode", 4)
add_node (live_capture, "Audio/Sink", "live-filter")
add_node (live_source, "Audio/Source", "live-filter", true)
audio.objects[ids[live_source]].properties["frame-mic.live-noise.protocol"] = "2"
set ("frame-mic.noise-mode", 4)
local function live_request ()
  return tonumber (stores.filters[0]["frame-mic.live-noise-request"])
end
local function live_active (mode)
  stores.filters[0]["frame-mic.live-noise-state"] = tostring (122 | (mode << 8) | ((live_request () >> 3) << 16))
end
live_active (4)
link (raw, live_capture)
audio.objects[ids[live_source]].outputs = 2
audio.objects[ids[loopback]].inputs = 2
link (live_source, loopback, "active", loopback, "31", "41")
advance (250)
assert (epoch () == "pending", "one active stereo channel cannot certify the loopback")
link (live_source, loopback, "active", "right", "31", "42")
advance (250)
assert (epoch () == "pending", "two links from one stereo output are incomplete")
link (live_source, loopback, "active", "right", "32", "42")
advance (250)
local live_epoch = epoch ()
assert (live_epoch:match ("^1/"))
select_source ("external-mic")
assert (epoch () == live_epoch and enabled (live_source), "external selection must preserve the warm live epoch")
select_source (mic)
probe_properties["frame-mic.capture-epoch"] = live_epoch
advance (250)
assert (status () == "ready")
link ("speaker", "echo_cancel_sink", "active", "playback")
links:remove ("playback")
assert (status () == "ready" and epoch () == live_epoch, "playback changes must not reset capture")
links:remove ("right")
assert (epoch () == "pending", "a lost warm link must invalidate the epoch immediately")
advance (250)
assert (status () == "pending" and epoch () == "pending", "losing FR invalidates a flowing probe")
audio.objects[ids[live_source]].outputs = 1
audio.objects[ids[loopback]].inputs = 1
advance (250)
live_epoch = epoch ()
probe_properties["frame-mic.capture-epoch"] = live_epoch
advance (250)
assert (status () == "ready", "a negotiated mono path needs only one port")
add_node ("live-switch-game", "Stream/Input/Audio", nil, false, mic)
link (mic, "live-switch-game")
set ("frame-mic.noise-mode", 6)
assert (settings["frame-mic.noise-deferred"] == 0 and enabled (live_source))
assert ((live_request () & 7) == 6 and epoch () == live_epoch)
advance (250)
assert (status () == "switching", "the old DSP cannot acknowledge a new request")
live_active (6)
advance (250)
assert (status () == "ready" and epoch () == live_epoch)
audio.objects[ids["live-switch-game"]].state = "suspended"
link (mic, "live-switch-game", "paused")
set ("frame-mic.noise-mode", 5)
assert (settings["frame-mic.noise-deferred"] == 0 and enabled (live_source))
assert ((live_request () & 7) == 5)
live_active (5)
advance (750)
assert (status () == "ready" and epoch () == live_epoch)

set ("frame-mic.noise-mode", 6)
stores.filters[0]["frame-mic.live-noise-state"] = tostring (122 | (5 << 8) | (6 << 12) | ((live_request () >> 3) << 16))
advance (250)
assert (status () == "fallback" and epoch () == live_epoch,
    "a failed switch with a healthy denoiser must leave the capture route ready")

local capture = "alsa_loopback_stream." .. raw
local function get_property (self, key) return self.properties[key] end
local function target (name, protocol, serial)
  return { get_property = get_property, properties = { ["node.name"] = name }, get_associated_proxy = function ()
    return { get_property = get_property, properties = { ["node.name"] = name, ["object.id"] = ids[name], ["object.serial"] = serial,
      ["frame-mic.live-noise.protocol"] = protocol } }
  end }
end
local silence = target ("frame_mic_protected_silence")
local public = target (mic)
local targets = { [mic] = public, frame_mic_protected_silence = silence }
local function protected_target (name, initial, explicit, tap, class)
  local event = {
    get_property = function (self, key) return self.props[key] end,
    props = { ["node.name"] = name, ["media.class"] = class or "Stream/Input/Audio",
      ["frame-mic.voice-tap"] = tap and "true", ["target.object"] = tap },
    om = { lookup = function (_, interest) return targets[interest[1][3]] end },
    flags = { has_defined_target = explicit },
    target = initial,
    set_data = function (self, _, chosen) self.target = chosen end,
  }
  hooks["frame-mic-protect-capture"] (event)
  return event.target
end
local bare = target (raw)
local live = target (live_source, "2")
targets[raw], targets[live_source] = bare, live
do
  local reset = { properties = setmetatable ({}, { __index = function () error ("empty WpProperties") end }),
                  get_property = function () error ("inspected a playback target") end }
  assert (protected_target ("frame-mic-tuner-play", reset, false, nil, "Stream/Output/Audio") == reset)
  reset.get_property = function () return nil end
  assert (protected_target (capture, reset) == live, "a reset target must not disrupt the prepared microphone")
end
assert (protected_target (capture, live) == live, "the hot path must keep the standard link")
assert (protected_target (capture, bare) == live, "a rescan must drive the registered DSP instead of silence")
targets[live_source] = target (live_source, "2", "retired")
assert (protected_target (capture, bare) == silence, "a retired host must not reclaim the public input")
targets[live_source] = nil
assert (protected_target (capture, bare) == silence, "a missing DSP must mute the public input")
assert (protected_target (capture, target (live_source)) == silence, "an older DSP can fail open")
assert (protected_target ("startup-game", bare) == public, "automatic capture must use the public Frame input")
assert (protected_target ("explicit-game", bare, true) == public, "an explicit built-in target must use the same pipeline")
targets.frame_mic_protected_silence = nil
assert (protected_target (capture, bare) == bare, "the native mic path must survive before the filter host is ready")
assert (protected_target ("startup-game", bare) == public,
    "an early recorder should keep the public mic when the host starts")
targets.frame_mic_protected_silence = silence
targets[live_source] = live
local external = target ("external-mic")
assert (protected_target ("external-game", external, true) == external, "preserve an explicit external target")
assert (protected_target ("eq_capture", external) == bare, "stock EQ must not pick a Bluetooth microphone")
-- Without a staging probe, e.g. during startup, a rescan can offer the
-- unfiltered microphone even though SteamOS RNN is available.
links:remove ("live-switch-game")
streams:remove (ids["live-switch-game"])
audio:remove (ids["live-switch-game"])
targets.ns_source = target ("ns_source")
targets.eq_source = target ("eq_source")
targets.frame_mic_ec_source = target ("frame_mic_ec_source")
set ("frame-mic.auto-gain", false)
set ("frame-mic.echo-cancel", true)
stores.filters[0]["frame-mic.compat-prepare-supported"] = nil
-- A disabled denoiser registering after the custom AEC can put EQ ahead
-- of AEC in WirePlumber's smart order, leaving the AEC off the public path.
for _, mode in ipairs ({ 4, 1 }) do
  set ("frame-mic.noise-mode", mode)
  assert (protected_target ("frame_mic_ec_capture", bare) == targets.eq_source,
      "the no-gain echo canceller must take EQ even when it is sorted last")
  assert (protected_target (live_capture, targets.eq_source) == targets.frame_mic_ec_source,
      "the shared filter must not skip the no-gain echo canceller")
end
set ("frame-mic.auto-gain", true)
local stock_echo = target ("echo_cancel_source")
assert (protected_target (live_capture, stock_echo) == stock_echo, "release the no-gain path when AGC returns")
-- A held recorder and an in-flight handoff must both honor a gain change.
targets.echo_cancel_source = stock_echo
add_node ("held-gain", "Stream/Input/Audio", nil, false, mic)
link (mic, "held-gain")
link ("echo_cancel_source", live_capture)
link (live_source, loopback)
stores.filters[0]["frame-mic.compat-prepare-supported"] = "1"
set ("frame-mic.noise-mode", 2)
assert (stores.default[ids.ns_capture]["target.object"] == "echo_cancel_source")
set ("frame-mic.auto-gain", false)
assert (enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source") and not enabled ("echo_cancel_sink"))
assert (stores.default[ids.ns_capture]["target.object"] == "frame_mic_ec_source")
for _, name in ipairs ({ live_capture, "ns_capture", "frame-mic-tuner-record-tap" }) do
  assert (protected_target (name, stock_echo, true, "echo_cancel_source") == targets.frame_mic_ec_source,
      "the active, spare and Voice Check inputs must all release the gain-enabled EC")
end
set ("frame-mic.echo-cancel", false)
assert (protected_target ("frame-mic-tuner-record-tap", stock_echo, true, "echo_cancel_source") == targets.eq_source)
assert (stores.default[ids.ns_capture]["target.object"] == "eq_source")
set ("frame-mic.auto-gain", true)
assert (stores.default[ids.ns_capture]["target.object"] == "eq_source")
set ("frame-mic.echo-cancel", true)
assert (stores.default[ids.ns_capture]["target.object"] == "echo_cancel_source")
set ("frame-mic.auto-gain", false)
assert (stores.default[ids.ns_capture]["target.object"] == "frame_mic_ec_source")
set ("frame-mic.noise-mode", 1)
-- A previous loopback target can still be the stock EC during a rescan.
set ("frame-mic.noise-mode", 4)
link ("echo_cancel_source", loopback)
set ("frame-mic.noise-mode", 2)
assert (stores.filters[0]["frame-mic.compat-prepare"]:match ("^2/"))
assert (protected_target (capture, stock_echo) == targets.frame_mic_ec_source,
    "a stale public target must not re-enable gain during preparation")
set ("frame-mic.noise-mode", 4)
stores.filters[0]["frame-mic.compat-prepare-supported"] = nil
links:remove ("held-gain")
streams:remove (ids["held-gain"])
audio:remove (ids["held-gain"])
link (raw, live_capture)
set ("frame-mic.noise-mode", 2)
assert (enabled ("ns_source") and not enabled (live_source) and (live_request () & 7) ~= 2)
assert (protected_target (capture, bare) == targets.ns_source, "stock RNN must take over from protected silence")
assert (protected_target ("ns_capture", bare) == targets.frame_mic_ec_source,
    "native RNN must use the separate echo canceller when auto gain is off")
assert (protected_target ("frame_mic_ec_capture", bare) == targets.eq_source,
    "the echo canceller must keep the stock EQ upstream")
set ("frame-mic.echo-cancel", false)
assert (protected_target ("ns_capture", bare) == targets.eq_source)
set ("frame-mic.auto-gain", true)
set ("frame-mic.noise-mode", 6)
targets.ns_source, targets.eq_source, targets.frame_mic_ec_source = nil, nil, nil
live_active (5)
add_node ("live-switch-game", "Stream/Input/Audio", nil, false, mic)
audio.objects[ids["live-switch-game"]].state = "running"
link (mic, "live-switch-game")
stores.filters[0]["frame-mic.compat-prepare-supported"] = "1"
stores.filters[0]["frame-mic.live-prepare-supported"] = "1"
local prepare_key = "frame-mic.compat-prepare"
local live_in_path = "frame-mic.live-noise-in-path"
links:remove (live_capture)
advance (5500)
assert (not enabled (live_source) and protected_target (capture, bare) == bare,
    "a failed live link must restore capture even while the game stays open")
link (raw, loopback)
local direct_recorder = "direct-filter-recorder"
add_node (direct_recorder, "Stream/Input/Audio", nil, false, "frame_mic_fft_v3_source")
link ("frame_mic_fft_v3_source", direct_recorder)
advance (2500)
assert (enabled (live_source) and stores.filters[0][prepare_key]:match ("^L/") and
    protected_target (capture, live) == bare and stores.filters[0][live_in_path] == "false",
    "the public probe can recover the DSP even when another recorder uses a different capture path")
links:remove (direct_recorder)
streams:remove (ids[direct_recorder])
audio:remove (ids[direct_recorder])
advance (3000)
assert (not enabled (live_source) and stores.filters[0][prepare_key] == "" and protected_target (capture, bare) == bare,
    "an unsuccessful probe must leave the working public input in place")

links:remove ("live-switch-game")
streams:remove (ids["live-switch-game"])
audio:remove (ids["live-switch-game"])
for _ = 1, 10 do
  add_node ("recovering-ptt", "Stream/Input/Audio", nil, false, mic)
  link (mic, "recovering-ptt")
  advance (250)
  links:remove ("recovering-ptt")
  streams:remove (ids["recovering-ptt"])
  audio:remove (ids["recovering-ptt"])
  advance (250)
  assert (protected_target (capture, live) == bare or not enabled (live_source))
end
local live_recovery_epoch = stores.filters[0][prepare_key]
assert (live_recovery_epoch:match ("^L/"), "short PTT cycles must not postpone the shared retry")
local compat_probe = "frame-mic-tuner-compat-health"
add_node (compat_probe, "Stream/Input/Audio", nil, false, live_source)
local props = audio.objects[ids[compat_probe]].properties
props["node.virtual"] = "true"
props["frame-mic.capture-health"] = "flowing"
props["frame-mic.capture-epoch"] = live_recovery_epoch
add_node ("live-switch-game", "Stream/Input/Audio", nil, false, mic)
link (mic, "live-switch-game")
link (raw, live_capture)
link (live_source, compat_probe)
advance (250)
assert (protected_target (capture, live) == bare, "PCM without the requested DSP must not replace the working input")
live_active (6)
advance (250)
assert (protected_target (capture, bare) == live and stores.filters[0][live_in_path] == "true",
    "the active game must be moved to the verified DSP with its public input intact")
link (live_source, loopback)
advance (250)
assert (stores.filters[0][prepare_key] == "" and stores.default[ids[loopback]]["target.object"] == live_source,
    "release the temporary probe and keep the verified public target across rescans")
links:remove (compat_probe)
streams:remove (ids[compat_probe])
audio:remove (ids[compat_probe])

set ("frame-mic.noise-mode", 1)
live_active (1)
links:remove (live_capture)
advance (5750)
link (raw, loopback)
advance (250)
probe_properties["frame-mic.capture-epoch"] = epoch ()
advance (250)
assert (status () == "fallback" and stores.filters[0][live_in_path] == "false",
    "an explicit Off recovery must not watchdog the disconnected DSP")
assert (not stores.default[ids[loopback]]["target.object"], "release the verified target when it no longer carries PCM")
set ("frame-mic.noise-mode", 6)
audio:remove (ids[live_capture])
local compatible = target ("frame_mic_fft_v3_source")
assert (enabled ("frame_mic_fft_v3_source") and protected_target (capture, compatible) == compatible,
    "the selected compatibility source must be admitted while the game still owns its stream")
assert (protected_target (capture, target ("frame_mic_fft_v2_source")) == silence,
    "a spare compatibility source must not be mistaken for the selected one")
targets.frame_mic_fft_v3_source = compatible
assert (protected_target (capture, bare) == compatible,
    "an independent filter must receive a consumer even if the smart order returns raw input")
targets.frame_mic_fft_v3_source = target ("frame_mic_fft_v3_source", nil, "retired")
assert (protected_target (capture, bare) == silence, "a retired independent filter must not reclaim capture")
targets.frame_mic_fft_v3_source = nil
stores.filters[0]["frame-mic.compat-prepare-supported"] = nil
set ("frame-mic.noise-mode", 2)
local stock = target ("ns_source")
assert (enabled ("ns_source") and protected_target (capture, stock) == stock,
    "the stock denoiser is also a valid compatibility route")
set ("frame-mic.noise-mode", 1)
targets.eq_source = target ("eq_source")
assert (protected_target (capture, bare) == targets.eq_source, "independent Off keeps the stock EQ")
set ("frame-mic.echo-cancel", true)
assert (protected_target (capture, bare) == stock_echo, "independent Off must not drop EC when AGC is on")

set ("frame-mic.echo-cancel", false)
set ("frame-mic.noise-mode", 4)
audio.objects[ids.eq_source].properties["node.link-group"] = "stock-eq"
audio.objects[ids.eq_capture].properties["node.link-group"] = "stock-eq"
link (raw, "eq_capture")
link ("eq_source", "frame_mic_fft_v2_capture")
link ("frame_mic_fft_v2_source", loopback)
stores.filters[0]["frame-mic.compat-prepare-supported"] = "1"
set ("frame-mic.noise-mode", 6)
local compat_epoch = stores.filters[0]["frame-mic.compat-prepare"]
assert (compat_epoch:match ("^6/") and enabled ("frame_mic_fft_v2_source") and
    settings["frame-mic.noise-deferred"] == 6,
    "the installed compatibility filter stays in use until its candidate has PCM")
add_node (compat_probe, "Stream/Input/Audio", nil, false, "frame_mic_fft_v3_source")
props = audio.objects[ids[compat_probe]].properties
props["node.virtual"] = "true"
props["frame-mic.capture-health"] = "flowing"
props["frame-mic.capture-epoch"] = compat_epoch
link ("eq_source", "frame_mic_fft_v3_capture")
link ("frame_mic_fft_v3_source", compat_probe)
advance (250)
assert (enabled ("frame_mic_fft_v2_source") and enabled ("frame_mic_fft_v3_source"),
    "retain the previous compatibility filter until the public source reaches the prepared candidate")
assert (stores.default[ids[loopback]]["target.object"] == "frame_mic_fft_v3_source",
    "request the public link change while both filters are available")
set ("frame-mic.noise-mode", 2)
assert (stores.filters[0][prepare_key] == compat_epoch and settings["frame-mic.noise-deferred"] == 2 and
    enabled ("frame_mic_fft_v2_source") and enabled ("frame_mic_fft_v3_source"),
    "a new request must preserve the filters involved in the current handoff")
set ("frame-mic.noise-mode", 6)
props["frame-mic.capture-health"] = "stalled"
link ("frame_mic_fft_v3_source", loopback)
advance (250)
assert (enabled ("frame_mic_fft_v2_source") and stores.filters[0][prepare_key] == compat_epoch,
    "a public link alone must not retire the old filter while the probe is stalled")
props["frame-mic.capture-health"] = "flowing"
audio.objects[ids.frame_mic_fft_v3_source].outputs = 2
audio.objects[ids[loopback]].inputs = 2
link ("frame_mic_fft_v3_source", loopback, "active", loopback, "31", "41")
link ("frame_mic_fft_v3_source", loopback, "paused", "right", "32", "42")
advance (250)
assert (enabled ("frame_mic_fft_v2_source") and stores.filters[0][prepare_key] == compat_epoch,
    "a flowing mono probe cannot complete a handoff while FR is paused")
links.objects.right.state = "active"
advance (250)
assert (not enabled ("frame_mic_fft_v2_source") and enabled ("frame_mic_fft_v3_source") and
    stores.filters[0]["frame-mic.compat-prepare"] == "", "retire the old filter and temporary probe after the handoff")
links:remove ("right")
audio.objects[ids.frame_mic_fft_v3_source].outputs = 1
audio.objects[ids[loopback]].inputs = 1

set ("frame-mic.noise-mode", 4)
props["frame-mic.capture-epoch"] = stores.filters[0][prepare_key]
link ("frame_mic_fft_v2_source", compat_probe)
advance (250)
assert (stores.default[ids[loopback]]["target.object"] == "frame_mic_fft_v2_source",
    "a second handoff can replace the first handoff's public target")
props["frame-mic.capture-health"] = "stalled"
link ("frame_mic_fft_v2_source", loopback)
advance (1000)
assert (enabled ("frame_mic_fft_v3_source") and not enabled ("frame_mic_fft_v2_source") and
    stores.default[ids[loopback]]["target.object"] == "frame_mic_fft_v3_source",
    "restore the preceding public target when the new source stops delivering PCM during handoff")
links:remove (compat_probe)
streams:remove (ids[compat_probe])
audio:remove (ids[compat_probe])

add_node (live_capture, "Audio/Sink", "live-filter")
audio.objects[ids[live_source]].properties["frame-mic.live-noise.protocol"] = "2"
set ("frame-mic.noise-mode", 4)
link (raw, live_capture)
link (live_source, loopback)
assert (enabled (live_source) and protected_target (capture, live) == live,
    "the cold DSP must own the public input before injecting a stall")
probe_properties["frame-mic.capture-health"] = "stalled"
probe_properties["frame-mic.capture-epoch"] = nil
-- The host reports no DSP callback, even though the shared nodes and links exist.
stores.filters[0]["frame-mic.live-noise-state"] = tostring (1 << 7)
advance (250)
assert (not enabled (live_source) and protected_target (capture, bare) == bare,
    "a cold linked DSP that never delivers PCM must release the game to a working input")

-- The bypass may also fail to construct a public link. Recover without reopening the game.
links:remove (loopback)
local game_link = links.objects["live-switch-game"]
assert (game_link and game_link.state == "active")
advance (500)
local unlinked_recovery_epoch = stores.filters[0][prepare_key]
assert (unlinked_recovery_epoch:match ("^L/") and enabled (live_source),
    "an unlinked bypass must not block shadow preparation")
assert (protected_target (capture, live) == bare and stores.filters[0][live_in_path] == "false",
    "keep the bypass target until the shadow path is verified")

add_node (compat_probe, "Stream/Input/Audio", nil, false, live_source)
props = audio.objects[ids[compat_probe]].properties
props["node.virtual"] = "true"
props["frame-mic.capture-health"] = "flowing"
props["frame-mic.capture-epoch"] = unlinked_recovery_epoch
link (raw, live_capture)
link (live_source, compat_probe)
advance (250)
assert (protected_target (capture, live) == bare, "shadow PCM must still have the requested DSP")
live_active (4)
advance (250)
assert (protected_target (capture, bare) == live and stores.filters[0][live_in_path] == "true")
link (live_source, loopback)
advance (250)
assert (stores.filters[0][prepare_key] == "" and links.objects["live-switch-game"] == game_link,
    "commit the recovered DSP without replacing the active game's capture link")

-- A failed port negotiation can outlive the host that triggered it.
local resets, rescans = 0, 0
local stream = audio.objects[ids[loopback]]
function stream:send_command (command)
  assert (command == "Suspend" and self.state == "error")
  resets = resets + 1
end
Plugin = { find = function (name)
  assert (name == "standard-event-source")
  return { call = function (_, action, scope)
    assert (action == "schedule-rescan" and scope == "linking")
    rescans = rescans + 1
  end }
end }
local function fail_loopback ()
  stream.state = "error"
  stream["state-changed"] (stream, "running", "error")
end
fail_loopback ()
stream.state = "running"
advance (250)
assert (resets == 0, "a self-recovered loopback must not be interrupted")
fail_loopback ()
advance (250)
assert (resets == 1 and rescans == 0)
replies[#replies] ()
assert (resets == 1 and rescans == 1 and links.objects["live-switch-game"] == game_link)
stream.state = "running"
stream["state-changed"] (stream, "error", "running")

-- A new selection should not have to wait for the background backoff.
stores.filters[0]["frame-mic.live-noise-state"] = tostring (1 << 7)
advance (750)
assert (stores.filters[0][prepare_key]:match ("^L/"))
advance (3000)
assert (stores.filters[0][prepare_key] == "")
advance (500)
set ("frame-mic.noise-mode", 3)
advance (250)
assert (stores.filters[0][prepare_key]:match ("^L/") and (live_request () & 7) == 3,
    "a new algorithm must get a fresh probe within the panel verification window")
