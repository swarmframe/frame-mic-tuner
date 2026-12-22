local managers, stores, timers = {}, {}, {}
local now, ready = 0
local settings = {
  ["frame-mic.echo-cancel"] = true,
  ["frame-mic.auto-gain"] = false,
  ["frame-mic.noise-mode"] = 1,
}
function Interest (value) return value end
Constraint, EventInterest = Interest, Interest
function SimpleEventHook () return { register = function () end } end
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
    self.objects[id] = object
    if self.callbacks["object-added"] then self.callbacks["object-added"] (self, object) end
    if self.callbacks["objects-changed"] then self.callbacks["objects-changed"] () end
  end
  function manager:remove (id)
    local object = self.objects[id]
    self.objects[id] = nil
    if self.callbacks["object-removed"] then self.callbacks["object-removed"] (self, object) end
  end
  managers[#managers + 1] = manager
  return manager
end
local settings_changed
local function set (key, value)
  settings[key] = value
  settings_changed ()
end
Settings = {
  get_int = function (key) return settings[key] or 0 end,
  get_boolean = function (key) return settings[key] or false end,
  subscribe = function (_, callback) settings_changed = callback; return 1 end,
  reset = function (key) set (key, 0) end,
}
Core = {
  sync = function (cb) cb () end,
  update_properties = function (props) ready = props["frame-mic.tracker-ready"] end,
  timeout_add = function (period, cb) timers[cb] = { next = now + period, period = period } end,
}
Json = { Raw = function (value) return { parse = function () return { name = value } end } end }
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
      ["node.link-group"] = group, ["target.object"] = target },
    connect = function () end,
    get_state = function (self) return self.state or "running" end,
  }
  audio:add (ids[name], node)
  if is_filter then filters:add (ids[name], node) end
  if class == "Stream/Input/Audio" then streams:add (ids[name], node) end
end
local function link (from, to, state)
  links:add (to, { ["global-properties"] = { ["link.input.node"] = ids[to], ["link.output.node"] = ids[from] },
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
assert (not ready and enabled ("frame_mic_ec_source") and not enabled ("echo_cancel_source"))
link (raw, "frame_mic_ec_capture")
link ("frame_mic_ec_source", loopback)
link (mic, "recorder")
link ("frame_mic_ec_filter_chain_playback", "speaker")
add_node ("idle-default", "Stream/Input/Audio")
audio.objects[ids["idle-default"]].state = "suspended"
add_node ("idle-targeted", "Stream/Input/Audio", nil, false, mic)
audio.objects[ids["idle-targeted"]].state = "suspended"
advance (250)
assert (ready == "true", "a complete recording path should pass the startup check")
advance (2000)
assert (enabled ("frame_mic_ec_source") and enabled ("eq_source"), "idle streams must not trigger filter fallback")
logged ("event=tracker.ready", 1)
logged ("event=route.verified recorders=1", 1)
for _, name in ipairs ({ "idle-default", "idle-targeted" }) do
  streams:remove (ids[name])
  audio:remove (ids[name])
end

audio:remove (ids.frame_mic_ec_sink)
filters:remove (ids.frame_mic_ec_sink)
assert (not enabled ("frame_mic_ec_source") and enabled ("echo_cancel_source"), "missing EC sink must fall back")
add_node ("frame_mic_ec_sink", "Audio/Sink", "ec", true)
assert (enabled ("frame_mic_ec_source"), "a new EC pair can be tried again")
links:remove ("speaker")
advance (1000)
assert (not enabled ("frame_mic_ec_source") and enabled ("echo_cancel_source"), "missing reference link must fall back")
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

set ("frame-mic.noise-mode", 4)
add_node ("frame_mic_fft_v2_source", "Audio/Source", "fft", true)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v2_source"))
add_node ("frame_mic_fft_v2_capture", "Audio/Sink", "fft")
assert (enabled ("frame_mic_fft_v2_source") and not enabled ("ns_source"))
audio:remove (ids.frame_mic_fft_v2_capture)
assert (enabled ("ns_source") and settings["frame-mic.noise-mode"] == 4)
add_node ("frame_mic_fft_v2_capture", "Audio/Sink", "fft")

links:remove (loopback)
advance (2000)
assert (not enabled ("echo_cancel_source") and not enabled ("eq_source") and not enabled ("ns_source"),
    "a failed native relink should bypass")
advance (2500)
logged ("event=route.bypassed", 1)
logged ("event=route.unverified", 1)
link (raw, loopback)
advance (1000)
logged ("noise_fallback=link_failed ec_fallback=link_failed bypass=true", 1)
assert (enabled ("frame_mic_ec_source") and enabled ("frame_mic_fft_v2_source"),
    "a stable bypass route should retry both requested filters")

links:remove (loopback)
advance (2000)
assert (not enabled ("echo_cancel_source") and not enabled ("eq_source"), "a failed retry should go back to bypass")
link (raw, loopback)
audio.objects[ids.recorder].state = "suspended"
link (mic, "recorder", "paused")
advance (250)
audio.objects[ids.recorder].state = "running"
link (mic, "recorder")
advance (2000)
assert (not enabled ("echo_cancel_source") and not enabled ("eq_source"), "the same recorder relinking must not reset the retry")

add_node ("second-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "second-recorder")
advance (1000)
assert (enabled ("frame_mic_ec_source") and enabled ("frame_mic_fft_v2_source"),
    "a new recorder should get its own retry")

links:remove (loopback)
advance (2000)
link (raw, loopback)
advance (2000)
assert (not enabled ("echo_cancel_source"), "the second recorder's retry should also be bounded")
set ("frame-mic.echo-cancel", false)
set ("frame-mic.echo-cancel", true)
advance (1000)
assert (enabled ("frame_mic_ec_source") and enabled ("eq_source"), "changing the requested filters should allow another retry")

links:remove ("recorder")
streams:remove (ids.recorder)
audio:remove (ids.recorder)
links:remove ("second-recorder")
streams:remove (ids["second-recorder"])
audio:remove (ids["second-recorder"])
add_node ("external-recorder", "Stream/Input/Audio", nil, false, "external-mic")
local previous_messages = #messages
advance (2000)
assert (#messages == previous_messages, "a recorder outside the built-in path must not produce route evidence")

streams:remove (ids["external-recorder"])
audio:remove (ids["external-recorder"])
streams.callbacks["objects-changed"] ()
set ("frame-mic.echo-cancel", false)
set ("frame-mic.noise-mode", 1)
add_node ("retry-recorder", "Stream/Input/Audio", nil, false, mic)
link (mic, "retry-recorder")
link (raw, loopback)
set ("frame-mic.noise-mode", 4)
advance (1000)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v2_source"), "a failed FFT route should fall back")
advance (750)
assert (enabled ("ns_source"), "the fallback must stay in place until the route is stable")
advance (250)
assert (enabled ("frame_mic_fft_v2_source"), "retry the filter while the same recorder is still running")
link (raw, "frame_mic_fft_v2_capture")
link ("frame_mic_fft_v2_source", loopback)
advance (1000)
assert (enabled ("frame_mic_fft_v2_source"), "the recovered filter should stay enabled")
link (raw, loopback)
advance (3000)
assert (enabled ("ns_source") and not enabled ("frame_mic_fft_v2_source"), "do not retry repeatedly on a broken route")
logged ("reason=noise_fallback_reconnected", 1)
