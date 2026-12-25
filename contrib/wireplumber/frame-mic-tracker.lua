-- SPDX-License-Identifier: MIT
-- Steam Frame のマイクのフィルターを、設定に合わせてオン・オフする WirePlumber スクリプト。
-- Valve の /etc/wireplumber/scripts/microphone-tracker.lua の代わりに動く（元のファイルは書き換えない）。
--
-- Keep one live capture through the Frame mic's selected processing chain.
-- The filter host discards this stream and apps continue to use the same public microphone.
-- 元と違うところ:
-- - エコー除去とノイズ除去を、それぞれ WirePlumber の設定で切れる（ノイズ除去は出力によらず設定どおり。
--   Valve は Frame のスピーカーのときだけ入れる）
--     wpctl settings --save frame-mic.echo-cancel false       # エコー除去を切る（すぐ反映・再起動後も残る）
--     wpctl settings --save frame-mic.noise-suppression true  # ノイズ除去を入れる
--     wpctl settings --save frame-mic.auto-gain false         # エコー除去の自動音量調整を切る
--   The live filter switches algorithms without moving the recording streams.
-- - 内蔵スピーカー出力では本体（echo_cancel_*）を使い、予備（echo_cancel_fallback_*、SteamOS 20261015 から）は
--   使わない。Valve は Frame のスピーカー以外の出力で予備を使い、その消す音の側を今の出力の手前に入れるが、
--   USB-C のドングルではそこから出力へのつながりが動き出せず、音が全部出なくなった（0.3.4）。予備のマイクの側だけを
--   使うと、消す音の側が動かないのでマイクが無音になる。本体の消す音の側は Frame のスピーカーの手前に入る
--   （20261015 より前と同じ）。本体と予備を両方入れると、自動音量調整が 2 回かかってマイクの声が大きくなりすぎる
-- - 「一定の雑音を消す」（Frame Mic Tuner のノイズ除去。frame-mic-denoise.conf を別プロセスで動かす）も、
--   frame-mic.noise-mode で切り替える。並びはいつもアプリ寄りの最後（エコー除去・Valve のノイズ除去の後ろ）。
--   WirePlumber は新しく来たフィルターを、ほかのフィルターの filter.smart.after に名前が無いかぎりマイク寄りに置くので、
--   Valve のマイクのフィルターの after に名前を足す（filters メタデータ。Valve の設定ファイルは書き換えない）
-- - 自動音量調整（frame-mic.auto-gain）: Valve のエコー除去には WebRTC の自動音量調整が入っていて、PipeWire の
--   起動中は切れない。オフにすると、同じ別プロセスの自動音量調整なしのエコー除去（frame_mic_ec_*）を Valve の
--   本体の代わりに入れる（並びは本体と同じ EQ のアプリ寄り。EQ の after に名前を足す）。そのプロセスが動いて
--   いないときは、自動音量調整をオフのままエコー除去だけを一時的に外す

local BUILTIN_SOURCE = "alsa_input.platform-sound.HiFi__Mic__source"
local BUILTIN_SOURCE_LOOPBACK = "alsa_loopback_device." .. BUILTIN_SOURCE
local BUILTIN_CAPTURE_LOOPBACK = "alsa_loopback_stream." .. BUILTIN_SOURCE
local BUILTIN_INPUT_NODES = { BUILTIN_SOURCE, BUILTIN_SOURCE_LOOPBACK }
-- 「一定の雑音を消す」のノードと smart filter の名前（contrib/denoise/frame-mic-denoise.conf）
local NS_FILTERS = {
  [3] = { source = "frame_mic_denoise_source", capture = "frame_mic_denoise_capture", name = "frame-mic-tuner-denoise" },
  [4] = { source = "frame_mic_fft_v2_source", capture = "frame_mic_fft_v2_capture", name = "frame-mic-tuner-fft-v2" },
  [5] = { source = "frame_mic_xiphrnn_source", capture = "frame_mic_xiphrnn_capture", name = "frame-mic-tuner-xiphrnn" },
  [6] = { source = "frame_mic_fft_v3_source", capture = "frame_mic_fft_v3_capture", name = "frame-mic-tuner-fft-v3" },
}
local ns_modes = {}
local watched_nodes = { eq_capture = true, echo_cancel_capture = true, ns_capture = true, ns_source = true }
for _, name in ipairs (BUILTIN_INPUT_NODES) do watched_nodes[name] = true end
local LIVE_SOURCE = "frame_mic_live_noise_source"
local LIVE_CAPTURE = "frame_mic_live_noise_capture"
local LIVE_FILTER = "frame-mic-tuner-live-noise"
local LIVE_REQUEST = "frame-mic.live-noise-request"
local LIVE_STATE = "frame-mic.live-noise-state"
local LIVE_STALLED = 1 << 7
local LIVE_IN_PATH = "frame-mic.live-noise-in-path"
local SILENCE_SOURCE = "frame_mic_protected_silence"
watched_nodes[LIVE_SOURCE], watched_nodes[LIVE_CAPTURE] = true, true
watched_nodes[SILENCE_SOURCE] = true
for mode, filter in pairs (NS_FILTERS) do
  ns_modes[filter.source] = mode
  watched_nodes[filter.capture] = true
  watched_nodes[filter.source] = true
end

local NOISE_KEY = "frame-mic.noise-mode"
local TRIAL_KEY = "frame-mic.noise-trial"
local DEFERRED_KEY = "frame-mic.noise-deferred"
local FFT_LEGACY = 3
local valve_noise = { ns_source = true, dsp_source = true }
local selected_ns, policy_noise, live_pair, selected_source_generation
local selected_ec, capture_for_source
local gain_off = false
local stock_gain = { echo_cancel_source = true, echo_cancel_sink = true,
  echo_cancel_fallback_source = true, echo_cancel_fallback_sink = true, dsp_source = true, dsp_sink = true }
local bypass_echo = false
local echo_enabled
local OWN_EC_SOURCE = "frame_mic_ec_source"
-- A missing private AEC never grants permission to turn gain back on.
local function noise_input ()
  if selected_ec then return OWN_EC_SOURCE end
  if echo_enabled and not gain_off and not bypass_echo then return "echo_cancel_source" end
  return "eq_source"
end
local tracker_ready = false
local bypass_filters = false
local COMPAT_REQUEST = "frame-mic.compat-prepare"
local COMPAT_SUPPORT = "frame-mic.compat-prepare-supported"
local COMPAT_PROBE = "frame-mic-tuner-compat-health"
local LIVE_PREPARE_SUPPORT = "frame-mic.live-prepare-supported"
local COMPAT_VALVE = { source = "ns_source", capture = "ns_capture" }
local SHARED_FILTER = { source = LIVE_SOURCE, capture = LIVE_CAPTURE }
local compat_stage, compat_route
local compat_generation, compat_retry_at = 0, 0
local function noise_mode ()
  local mode = Settings.get_int (NOISE_KEY)
  if mode > 0 then return mode end
  if Settings.get_boolean ("frame-mic.steady-noise") then return 3 end
  return Settings.get_boolean ("frame-mic.noise-suppression") and 2 or 1
end
local linking = require ("linking-utils")

-- Protect the input leg of the public loopback while allowing its selected
-- denoiser to change without replacing the public source.
SimpleEventHook {
  name = "frame-mic-protect-capture",
  after = "linking/get-filter-from-target",
  before = "linking/prepare-link",
  interests = { EventInterest { Constraint { "event.type", "=", "select-target" } } },
  execute = function (event)
    if not tracker_ready then return end
    local _, om, item, _, flags, target = linking:unwrap_select_target_event (event)
    if not om or not item or not flags then return end
    -- During a rescan a reset session item can still expose a truthy Lua
    -- properties wrapper with no WpProperties inside. get_property handles it.
    local class = item:get_property ("media.class")
    if class == "Stream/Output/Audio" then return end
    local name = item:get_property ("node.name")
    if not name and not class then return end
    local target_name = target and target:get_property ("node.name")
    -- Removing a smart filter from the chain during handoff can make the
    -- stock EQ follow the highest-priority Bluetooth/USB source instead.
    if name == "eq_capture" then
      flags.can_passthrough = false
      event:set_data ("target", om:lookup { type = "SiLinkable", Constraint { "node.name", "=", BUILTIN_SOURCE } })
      return
    end
    if name == "frame-mic-tuner-record-tap" and item:get_property ("frame-mic.voice-tap") == "true" then
      local input = item:get_property ("target.object")
      if stock_gain[input] or input == OWN_EC_SOURCE or input == "eq_source" then input = noise_input () end
      if input == BUILTIN_SOURCE or input == "eq_source" or input == "echo_cancel_source" or
          input == "frame_mic_ec_source" then
        flags.can_passthrough = false
        event:set_data ("target", om:lookup { type = "SiLinkable", Constraint { "node.name", "=", input } })
        return
      end
    end
    local public_target = compat_stage and (compat_stage.committed and compat_stage.source or compat_stage.previous_source) or
        compat_route and compat_route.source
    -- Even a recovery probe can have inherited a stale stock input.
    if gain_off and stock_gain[public_target] then
      public_target = bypass_filters and BUILTIN_SOURCE or noise_input ()
    end
    local probe_target = name == COMPAT_PROBE and compat_stage and compat_stage.source
    if probe_target or (name == BUILTIN_CAPTURE_LOOPBACK and public_target and
        (not bypass_filters or (compat_stage and compat_stage.live_pair))) then
      local candidate = om:lookup {
        type = "SiLinkable", Constraint { "node.name", "=", probe_target or public_target },
      }
      if candidate then
        flags.can_passthrough = false
        event:set_data ("target", candidate)
        return
      end
    end
    local prepared = compat_stage and not compat_stage.live_pair and
        (compat_stage.capture == name or compat_stage.previous_capture == name) and compat_stage or
        compat_route and compat_route.capture == name and compat_route
    if prepared then
      local input = om:lookup {
        type = "SiLinkable", Constraint { "node.name", "=", prepared.upstream },
      }
      if input then
        flags.can_passthrough = false
        event:set_data ("target", input)
        return
      end
    end
    -- WirePlumber sorts even disabled filters. A denoiser registered after
    -- our AEC can move it behind EQ, where eq_capture's raw-device pin
    -- leaves it out of the path. Connect both sides of the selected AEC.
    if not bypass_filters or (compat_stage and compat_stage.live_pair) then
      local input
      if selected_ec and name == "frame_mic_ec_capture" then
        input = "eq_source"
      elseif selected_ns and name == capture_for_source (selected_ns) then
        input = noise_input ()
      elseif policy_noise == 2 and name == BUILTIN_CAPTURE_LOOPBACK and
          (not valve_noise[target_name] or (gain_off and stock_gain[target_name])) then
        input = COMPAT_VALVE.source
      elseif policy_noise == 2 and name == COMPAT_VALVE.capture then
        input = noise_input ()
      elseif policy_noise == 1 and not selected_ns and name == BUILTIN_CAPTURE_LOOPBACK then
        input = noise_input ()
      end
      if input then
        local candidate = om:lookup { type = "SiLinkable", Constraint { "node.name", "=", input } }
        if candidate then
          flags.can_passthrough = false
          event:set_data ("target", candidate)
          return
        end
      end
    end
    if name ~= BUILTIN_CAPTURE_LOOPBACK then
      if target_name ~= BUILTIN_SOURCE or watched_nodes[name] or item:get_property ("steamos.mic_filter") == "true"
          or class ~= "Stream/Input/Audio" or item:get_property ("node.virtual") == "true" then return end
      if noise_mode () == 1 then return end
      -- Early recorders can keep the stable public source through host startup.
      local public_mic = om:lookup {
        type = "SiLinkable", Constraint { "node.name", "=", BUILTIN_SOURCE_LOOPBACK },
      }
      if public_mic then
        flags.can_passthrough = false
        event:set_data ("target", public_mic)
        return
      end
      if bypass_filters or policy_noise == 1 then return end
    elseif bypass_filters then
      return
    elseif selected_ns then
      -- A rescan can offer raw input even after the selected filter appears.
      -- Silence would starve a passive filter. Drive the current generation
      -- of the shared or independent filter, never a retired host.
      local candidate = target_name == selected_ns and target or om:lookup {
        type = "SiLinkable", Constraint { "node.name", "=", selected_ns },
      }
      local node = candidate and candidate:get_associated_proxy ("node")
      local generation = node and (node:get_property ("object.serial") or node:get_property ("object.id"))
      if generation and generation == selected_source_generation and
          (not live_pair or node:get_property ("frame-mic.live-noise.protocol") == "2") then
        flags.can_passthrough = false
        event:set_data ("target", candidate)
        return
      end
    end
    if noise_mode () == 1 or policy_noise == 1 then return end
    if not live_pair and not bypass_filters and policy_noise == 2 and valve_noise[target_name] then
      return
    end
    -- Until the external host has published the silence node, preserve the
    -- route selected by WirePlumber, including during cold start or host loss.
    local silence = om:lookup {
      type = "SiLinkable", Constraint { "node.name", "=", SILENCE_SOURCE },
    }
    if not silence then return end
    flags.can_passthrough = false
    event:set_data ("target", silence)
  end,
}:register ()
-- 自動音量調整なしのエコー除去のノードと、マイク側の smart filter の名前（同じファイル）
local OWN_EC_SINK = "frame_mic_ec_sink"
local OWN_EC_PLAYBACK = "frame_mic_ec_filter_chain_playback"
local OWN_EC_NODES = { OWN_EC_SOURCE, OWN_EC_SINK, "frame_mic_ec_capture", OWN_EC_PLAYBACK }
for _, name in ipairs (OWN_EC_NODES) do
  watched_nodes[name] = true
end
local OWN_EC_FILTER = "frame-mic-tuner-ec-source"
local ECHO_KEY = "frame-mic.echo-cancel"
local GAIN_KEY = "frame-mic.auto-gain"
local WARM_KEY = "frame-mic.capture-warm"
local PROBE_RETRY_KEY = "frame-mic.capture-probe-retry"
local EPOCH_KEY = "frame-mic.capture-epoch"
local CAPTURE_STATUS_KEY = "frame-mic.capture-status"
local ROUTE_STARTUP_CHECKS = 20

local state = {
  stream_count = 0,
  frame_capture = false,
  keep_warm = false,
  source = "",  -- 既定のマイク（default.audio.source の名前）
  sink = "",
}
local ready_metadata
local policy_generation = 0
local managers_ready = false
local route_timer = false
local route_plan = nil
local route_failures = 0
local ROUTE_CONFIRM_CHECKS = 4
local FALLBACK_RETRY_CHECKS = 8
local paused_checks = 0
local fallback_retry_at = 0
local fallback_retry_delay = FALLBACK_RETRY_CHECKS
local warm_stall_retried = false
local warm_wait_checks, warm_retry_checks, warm_retry_delay = 0, 0, 8
local warm_signature, warm_generation = nil, 0
local warm_epoch
local warm_links = {}
local module_wait_checks = 0
local stock_noise_failed = false
local backup_noise_failed = false
local route_tick = 0
local recorder_started = {}
local microphone_generation
local stalled_checks = 0
local muted_checks = 0
local muted_retry = false
local muted_loopback
local ec_pair = nil
local ec_fallback = false
local noise_pair = nil
local noise_fallback = false
local trial_mode, trial_base, trial_generation, applied_trial = 0, 0, 0, 0
local frame_recorders = {}
local live_request_metadata, live_request_pair
local requested_noise, requested_echo
local missing_ec_node, missing_noise_node
local diagnosed_route
local bypass_checks = 0

local function set_warm_epoch (metadata, value)
  if metadata and metadata:find (0, EPOCH_KEY) ~= value then
    metadata:set (0, EPOCH_KEY, "Spa:String", value)
  end
end

local function set_capture_status (metadata, value)
  if metadata and metadata:find (0, CAPTURE_STATUS_KEY) ~= value then
    metadata:set (0, CAPTURE_STATUS_KEY, "Spa:String", value)
  end
end

local function live_metadata_int (metadata, key)
  local value = metadata and math.tointeger (tonumber ((metadata:find (0, key))))
  return value and value > 0 and value or 0
end

-- フィルターのノード（Valve の設定で steamos.mic_filter = true が付いているもの）
local filters_om = ObjectManager {
  Interest {
    type = "node",
    -- ノードの情報側のプロパティなので type = "pw" が要る（既定の pw-global だと一致しない）
    Constraint { "steamos.mic_filter", "=", "true", type = "pw" },
  }
}
local audio_nodes = ObjectManager { Interest { type = "node" } }
local links_om = ObjectManager { Interest { type = "link" } }

-- フィルターの有効・無効を書き込む先（filters）と、既定のマイク（default）
local metadata_om = ObjectManager {
  Interest {
    type = "metadata",
    Constraint { "metadata.name", "c", "filters", "default" },
  }
}

local function has_features (object, features)
  return object:get_active_features () & features == features
end

local function node_properties (node)
  if has_features (node, Features.PipewireObject.MINIMAL) then return node.properties end
end

local function find_metadata (name)
  for metadata in metadata_om:iterate () do
    if has_features (metadata, Feature.Proxy.BOUND | Feature.Metadata.DATA) then
      local props = metadata["global-properties"]
      if props and props["metadata.name"] == name then return metadata end
    end
  end
end

local VALVE_CAPTURE_STAGES = {
  eq_source = "eq_capture",
  echo_cancel_source = "echo_cancel_capture",
  echo_cancel_fallback_source = "echo_cancel_fallback_capture",
  ns_source = "ns_capture",
  dsp_source = "dsp_capture",
}
for source, capture in pairs (VALVE_CAPTURE_STAGES) do
  watched_nodes[source], watched_nodes[capture] = true, true
end
watched_nodes[BUILTIN_CAPTURE_LOOPBACK] = true

local function managed_filter (name)
  return VALVE_CAPTURE_STAGES[name] or ns_modes[name] or name == LIVE_SOURCE
      or name == OWN_EC_SOURCE or name == OWN_EC_SINK
      or name == "echo_cancel_sink" or name == "echo_cancel_fallback_sink" or name == "dsp_sink"
end

local function node_enabled (name, mode, fallback, passive_capture, processing)
  if bypass_filters and not (compat_stage and compat_stage.live_pair) then return false end
  if not processing then
    return passive_capture[name] == true
  end
  if ns_modes[name] or name == LIVE_SOURCE then return name == selected_ns end
  if name == "eq_source" then return true end
  if name == "ns_source" then return not live_pair and mode == 2 end
  if name == "dsp_source" or name == "dsp_sink" then return not live_pair and not bypass_echo and not fallback and mode == 2 end
  if bypass_echo or not echo_enabled then return false end
  if name == OWN_EC_SOURCE or name == OWN_EC_SINK then return selected_ec end
  return not gain_off and (name == "echo_cancel_source" or name == "echo_cancel_sink")
end

-- Preserve the effective runtime order, and restore it only if our write is
-- still the current value on the same node and metadata object.
local order_overrides = {}
local ORDER_KEY = "filter.smart.after"
local function put_own_filters (metadata, props, name, noise_name, own_echo)
  if props["media.class"] ~= "Audio/Source" then return end
  local id = props["object.id"]
  local generation = props["object.serial"] or id
  local current = metadata:find (id, ORDER_KEY)
  local override = order_overrides[id]
  if override and (current ~= override.value or generation ~= override.generation
      or metadata ~= override.metadata) then
    override = nil
    order_overrides[id] = nil
  end
  local previous = current
  if override then previous = override.previous end
  local additions = {}
  if noise_name then additions[#additions + 1] = noise_name end
  if own_echo and name == "eq_source" then additions[#additions + 1] = OWN_EC_FILTER end
  local value = previous
  if #additions > 0 then
    local base = previous or props[ORDER_KEY]
    local values = {}
    if base ~= nil then
      local json = Json.Raw (base)
      if not json or not json:is_array () then return end
      values = json:parse ()
      if type (values) ~= "table" then return end
    end
    local present = {}
    for _, entry in ipairs (values) do
      if type (entry) ~= "string" then return end
      present[entry] = true
    end
    local original_count = #values
    for _, addition in ipairs (additions) do
      if not present[addition] then values[#values + 1] = addition end
    end
    if #values ~= original_count then value = Json.Array (values):to_string () end
  end
  if current ~= value then metadata:set (id, ORDER_KEY, "Spa:String:JSON", value) end
  if value ~= previous then
    order_overrides[id] = { generation = generation, metadata = metadata, previous = previous, value = value }
  else
    order_overrides[id] = nil
  end
end

-- 既定の名前（{ "name": "..." }）。無ければ ""
local function default_name (defaults, key)
  local value = defaults:find (0, key)
  if type (value) ~= "string" then
    return ""
  end
  local parsed = Json.Raw (value):parse ()
  return type (parsed) == "table" and parsed.name or ""
end

-- 既定のマイクを読み直す
local function read_defaults ()
  local defaults = find_metadata ("default")
  state.source = defaults and default_name (defaults, "default.audio.source") or ""
  state.sink = defaults and default_name (defaults, "default.audio.sink") or ""
  return defaults
end

local function set_disabled (metadata, id, value)
  if metadata:find (id, "filter.smart.disabled") ~= value then
    metadata:set (id, "filter.smart.disabled", "Spa:String:JSON", value)
  end
end

local function restore_compat_filter (route)
  if route and route.filters and has_features (route.filters, Feature.Proxy.BOUND | Feature.Metadata.DATA) and
      route.filters:find (route.source_id, "filter.smart") == "false" then
    route.filters:set (route.source_id, "filter.smart", route.old_smart_type or "Spa:String:JSON", route.old_smart)
  end
end

local function restore_target (route)
  if route and route.defaults and has_features (route.defaults, Feature.Proxy.BOUND | Feature.Metadata.DATA) and
      route.defaults:find (route.id, "target.object") == route.target then
    route.defaults:set (route.id, "target.object", route.old_type or "Spa:String", route.old_target)
  end
end

local function restore_compat_target (route)
  if not route then return end
  restore_compat_filter (route)
  restore_target (route.public_target)
  restore_target (route)
end

local function pin_target (route, defaults, id, target)
  if not defaults or not id then return end
  route.defaults, route.id, route.target = defaults, id, target
  route.old_target, route.old_type = defaults:find (id, "target.object")
  defaults:set (id, "target.object", "Spa:String", target)
end

-- A switch can straddle an AGC toggle or an AEC restart. Update both
-- the probe's expected input and its metadata pin, keeping the original
-- target for cleanup. A live recovery only pins the public loopback.
local function refresh_stage_input (route, input)
  if not route or not route.capture then return end
  -- With independent NS off the public loopback itself consumes EQ or EC.
  if route.previous_mode == 1 and not route.previous_capture then route.previous_source = input end
  if route.upstream == input then return end
  route.upstream = input
  if route.defaults and has_features (route.defaults, Feature.Proxy.BOUND | Feature.Metadata.DATA) and
      route.defaults:find (route.id, "target.object") == route.target then
    route.target = input
    route.defaults:set (route.id, "target.object", "Spa:String", input)
  end
end

capture_for_source = function (name)
  if name == BUILTIN_SOURCE_LOOPBACK then return BUILTIN_CAPTURE_LOOPBACK end
  if name == LIVE_SOURCE then return LIVE_CAPTURE end
  if name == OWN_EC_SOURCE then return "frame_mic_ec_capture" end
  local mode = ns_modes[name]
  return mode and NS_FILTERS[mode].capture or VALVE_CAPTURE_STAGES[name]
end

local function node_generation (live_nodes, names)
  local ids = {}
  for i, name in ipairs (names) do
    local entry = live_nodes[name]
    if not entry then return nil, name .. ":missing" end
    if entry.state == "error" then return nil, name .. ":error" end
    ids[i] = entry.generation
  end
  return table.concat (ids, ":")
end

local valve_echo = { echo_cancel_source = true, dsp_source = true }
local function echo_stage_for_route ()
  if not echo_enabled or bypass_echo then return nil end
  if gain_off then return selected_ec and OWN_EC_SOURCE or nil end
  return valve_echo
end

-- Use negotiated DSP ports: even a mono stream may be remixed to FL/FR.
-- A second link to the same port cannot replace a missing channel.
local function complete_channels (destination, incoming)
  if not destination then return false end
  local first
  for _, link in ipairs (incoming) do
    if link.active then
      local source = link.source
      if not source then return false end
      if not destination.stereo_in and
          not (destination.name == BUILTIN_CAPTURE_LOOPBACK and source.stereo_out) then return true end
      if not link.input_port or not link.output_port then return false end
      if first then
        return first.source == source and first.input_port ~= link.input_port and
            (not source.stereo_out or first.output_port ~= link.output_port)
      end
      first = link
    end
  end
  return false
end

local function recording_routes (defaults)
  local nodes, by_name, by_serial, by_path, inputs = {}, {}, {}, {}, {}
  local health_probe, compat_probe
  for node in audio_nodes:iterate () do
    local props = node_properties (node)
    local id, name = props and props ["object.id"], props and props ["node.name"]
    if id and name then
      local recorder = props ["media.class"] == "Stream/Input/Audio" and props ["node.virtual"] ~= "true"
          and props ["frame-mic.voice-standby"] ~= "true"
      local entry = { name = name, group = props ["node.link-group"], id = id,
        stereo_in = node:get_n_input_ports () == 2, stereo_out = node:get_n_output_ports () == 2,
        serial = props ["object.serial"] or id,
        recorder = recorder,
        target = props ["target.object"], target_id = props ["node.target"],
        frame_source = name == BUILTIN_SOURCE_LOOPBACK or
            (props ["steamos.mic_filter"] == "true" and capture_for_source (name)),
        dont_move = props ["node.dont-move"] == "true", running = recorder and node:get_state () == "running" }
      nodes[id] = entry
      if name == "frame-mic-tuner-capture-health" and props ["node.virtual"] == "true" then
        health_probe = { id = id, status = props ["frame-mic.capture-health"],
          warm = props [WARM_KEY] == "true", epoch = props [EPOCH_KEY] }
      end
      if name == COMPAT_PROBE and props ["node.virtual"] == "true" then
        compat_probe = { id = id, status = props ["frame-mic.capture-health"], epoch = props [EPOCH_KEY] }
      end
      by_name[name] = entry
      by_serial[entry.serial] = entry
      if props["object.path"] then by_path[props["object.path"]] = entry end
    end
  end
  local ec_playback_linked = false
  for link in links_om:iterate () do
    local props = has_features (link, Features.PipewireObject.MINIMAL) and link ["global-properties"]
    local input, output = props and props ["link.input.node"], props and props ["link.output.node"]
    if input and output then
      local incoming = inputs[input] or {}
      incoming[#incoming + 1] = { proxy = link, source = nodes[output], active = link.state == "active",
        input_port = props["link.input.port"], output_port = props["link.output.port"],
        serial = props["object.serial"] or props["object.id"] }
      inputs[input] = incoming
      -- The reference link is allowed to be paused while the speakers are quiet.
      if nodes[output] and nodes[output].name == OWN_EC_PLAYBACK then
        ec_playback_linked = ec_playback_linked or link.state == "active" or link.state == "paused"
      end
    end
  end

  for id, incoming in pairs (inputs) do
    incoming.complete = complete_channels (nodes[id], incoming)
  end
  local monitored, current, monitors_loopback, monitors_other_frame = {}, {}, false, false
  local pending, started = false, {}
  for id, node in pairs (nodes) do
    if node.recorder and (node.name ~= "frame-mic-tuner-record" or node.running) then
      local previous = recorder_started[node.serial]
      local since = previous and previous.running == node.running and previous.since or route_tick
      started[node.serial] = { since = since, running = node.running }
      local incoming = inputs[id]
      local frame_inputs, active_frame, other_source, active_other = {}, false, false, false
      frame_inputs.complete = incoming and incoming.complete
      for _, link in ipairs (incoming or {}) do
        if link.source then
          if link.source.frame_source then
            frame_inputs[#frame_inputs + 1] = link
            active_frame = active_frame or link.active
            if link.active then
              if link.source.name == BUILTIN_SOURCE_LOOPBACK then monitors_loopback = true
              else monitors_other_frame = true end
            end
          else
            other_source = true
            active_other = active_other or link.active
          end
        end
      end
      local running = node.running
      -- A paused game can resume immediately. Keep the established policy
      -- while it still has a Frame link or is in the middle of opening one.
      if not active_frame and not active_other and (#frame_inputs > 0 or route_tick - since < 4) then
        local target = by_name[node.target] or by_serial[node.target] or nodes[node.target_id]
        local name = target and target.name or node.target
        pending = pending or #frame_inputs > 0 or capture_for_source (name) ~= nil
            or (not name and not node.target_id and state.source == BUILTIN_SOURCE_LOOPBACK)
      end
      -- A paused Frame link can outlive a switch to a working external input.
      if active_frame or (not active_other and #frame_inputs > 0 and (running or frame_recorders[node.serial])) then
        current[node.serial] = true
        if active_frame or running then monitored[#monitored + 1] = frame_inputs end
      elseif not other_source and frame_recorders[node.serial] then
        -- Keep a previously observed Frame recorder through a relink only
        -- while its effective target still permits the Frame path.
        local target = defaults and not node.dont_move and defaults:find (id, "target.object")
        local target_id = defaults and not node.dont_move and defaults:find (id, "target.node")
        if not target and not target_id then
          target, target_id = node.target, node.target_id
        end
        local destination = by_name[target] or by_path[target] or by_serial[target]
            or (not target and nodes[target_id])
        local name = destination and destination.name or target
        if capture_for_source (name) or (not target and not target_id and state.source == BUILTIN_SOURCE_LOOPBACK) then
          current[node.serial] = true
          if running then monitored[#monitored + 1] = {} end
        end
      end
    end
  end
  frame_recorders = current
  recorder_started = started

  -- When nobody is recording, monitor the same shared path from the warm
  -- client. It must be connected to the built-in public source to be evidence.
  local real_count = #monitored
  local probe_input
  if health_probe then
    local incoming = inputs[health_probe.id]
    for _, link in ipairs (incoming or {}) do
      if incoming.complete and link.active and link.source and link.source.name == BUILTIN_SOURCE_LOOPBACK then
        probe_input = incoming
        break
      end
    end
  end
  local warm_input = probe_input and health_probe.warm and probe_input
  local health
  if probe_input and not monitors_other_frame then
    if monitors_loopback then
      health = health_probe
    elseif real_count == 0 and state.keep_warm and warm_input then
      monitored[1] = warm_input
      monitors_loopback = true
      health = health_probe
    end
  end
  local function connected_recordings (filter_source, require_all, paths, signature, excluded)
    require_all = not not require_all
    local through_filter
    local function connected (incoming, filtered, depth)
      if not incoming or not incoming.complete then return false end
      local active = false
      for _, link in ipairs (incoming) do
        if link.active then
          if not link.source or not through_filter (link.source, filtered, depth) then return false end
          if signature and link.serial then signature[link.serial] = link.proxy end
          active = true
        end
      end
      return active
    end
    through_filter = function (source, filtered, depth)
      -- A stale link must not certify a warm route or a recovery probe.
      if (gain_off and stock_gain[source.name]) or (excluded and excluded[source.name]) then return false end
      if source.name == BUILTIN_SOURCE then return filtered end
      if depth == 0 then return false end
      local capture = by_name[capture_for_source (source.name)]
      return capture and capture.group and capture.group == source.group
          and connected (inputs[capture.id], filtered or source.name == filter_source
              or (type (filter_source) == "table" and filter_source[source.name]), depth - 1)
    end
    -- The filter chain is shared. A problem confined to one recorder should
    -- not replace a route that another recorder is successfully using.
    paths = paths or monitored
    for _, incoming in ipairs (paths) do
      local valid = connected (incoming, filter_source == nil, 8)
      if valid ~= require_all then return valid end
    end
    return require_all or #paths == 0
  end
  local loopback = by_name[BUILTIN_SOURCE_LOOPBACK]
  local muted = monitors_loopback and not monitors_other_frame and loopback and loopback.serial == muted_loopback
  local function active_source (name)
    local destination = by_name[name]
    local incoming = destination and inputs[destination.id]
    if not incoming or not incoming.complete then return nil end
    local from
    for _, link in ipairs (incoming) do
      if link.active and link.source then
        if from and from ~= link.source.name then return nil end
        from = link.source.name
      end
    end
    return from
  end
  local public_input = active_source (BUILTIN_CAPTURE_LOOPBACK)
  local capture = by_name[BUILTIN_CAPTURE_LOOPBACK]
  local incoming = capture and inputs[capture.id]
  if health_probe and incoming and not incoming.complete and #incoming == 1 then
    local link = incoming[1]
    if link.active and link.source and link.source.name == LIVE_SOURCE and link.source.stereo_out and
        capture.stereo_in then
      health_probe.partial_live_link = link.serial
    end
  end
  local old_capture = public_input and (ns_modes[public_input] or public_input == LIVE_SOURCE or
      public_input == "ns_source" or public_input == "dsp_source")
      and capture_for_source (public_input)
  local upstream = old_capture and active_source (old_capture) or not old_capture and public_input
  local on_public = compat_stage and public_input == compat_stage.source
  local compat_input = compat_probe and inputs[compat_probe.id]
  local prepared = compat_stage and compat_probe and compat_probe.epoch == compat_stage.epoch and
      compat_probe.status == "flowing" and compat_input and connected_recordings (compat_stage.source, true, { compat_input })
  if prepared and not compat_stage.live_pair then
    prepared = active_source (compat_stage.capture) == compat_stage.upstream
  end
  if prepared and compat_stage.source == LIVE_SOURCE then
    local metadata = find_metadata ("filters")
    local request = live_metadata_int (metadata, LIVE_REQUEST)
    local live_state = live_metadata_int (metadata, LIVE_STATE)
    local echo_stage = echo_stage_for_route ()
    local active = (live_state >> 8) & 7
    local mode = compat_stage.mode or requested_noise
    local applied = request > 0 and (request & 7) == mode and (request >> 3) == (live_state >> 16) and
        active == mode and ((live_state >> 12) & 7) ~= mode
    prepared = (applied or (compat_stage.live_pair and compat_stage.committed and active ~= 0)) and
        (not echo_stage or ((not selected_ec or ec_playback_linked) and
            connected_recordings (echo_stage, true, { compat_input })))
  end
  return connected_recordings, ec_playback_linked or #monitored == 0, real_count, next (current) ~= nil,
      health, muted, #monitored, warm_input, pending, health_probe, upstream, prepared, on_public, public_input, old_capture
end

-- すべてのフィルターを今の状態に合わせる
local apply_all

local function verify_warm_route (routes, warm_input, probe, ec_playback_linked)
  if not state.keep_warm or not microphone_generation then return end
  local signature, linked = nil, {}
  local metadata = find_metadata ("filters")
  local live_state = live_metadata_int (metadata, LIVE_STATE)
  local request = live_metadata_int (metadata, LIVE_REQUEST)
  local using_live = not bypass_filters and selected_ns == LIVE_SOURCE
  local active = (live_state >> 8) & 7
  local live_ack = request > 0 and (request & 7) == requested_noise and (live_state >> 16) == (request >> 3)
  local live_failed = using_live and live_ack and ((live_state >> 12) & 7) == requested_noise
  local mode = bypass_filters and 1 or (using_live and requested_noise or policy_noise)
  local echo = not bypass_filters and echo_stage_for_route ()
  if warm_input and microphone_generation and mode ~= 0
      and (bypass_filters or bypass_echo or not requested_echo or selected_ec or ec_fallback)
      and (not NS_FILTERS[mode] or selected_ns) then
    local path = { warm_input }
    local noise = not bypass_filters and (selected_ns or (mode == 2 and valve_noise))
    local excluded = {}
    for name in pairs (ns_modes) do excluded[name] = name ~= selected_ns end
    excluded[LIVE_SOURCE] = not using_live
    if using_live or mode ~= 2 then
      for name in pairs (valve_noise) do excluded[name] = true end
    end
    excluded.eq_source = bypass_filters
    excluded.echo_cancel_fallback_source = true
    excluded[OWN_EC_SOURCE] = echo ~= OWN_EC_SOURCE
    excluded.echo_cancel_source = echo ~= valve_echo
    local echo_ok = not echo or ((not selected_ec or ec_playback_linked)
        and routes (echo, true, path, linked, excluded))
    if echo_ok and routes (noise or nil, true, path, linked, excluded) then
      local serials = {}
      for serial in pairs (linked) do serials[#serials + 1] = serial end
      table.sort (serials)
      signature = table.concat (serials, ",")
    end
  end
  if signature and signature ~= warm_signature then
    warm_generation = warm_generation + 1
    -- The live DSP measures its own warmup. The probe certifies topology and
    -- flow once, so switching DSP on unchanged links needs no second warmup.
    warm_epoch = ("%d/%d/%s"):format (using_live and 1 or mode, warm_generation, signature)
  elseif not signature then
    warm_epoch = nil
  end
  warm_signature = signature
  warm_links = signature and linked or {}
  set_warm_epoch (metadata, warm_epoch or "pending")
  if using_live and not live_failed and not (live_ack and active == requested_noise) then
    set_capture_status (metadata, active == 0 and "pending" or "switching")
  elseif warm_epoch and probe.status == "flowing" and probe.epoch == warm_epoch then
    local degraded = live_failed or noise_fallback or ec_fallback or stock_noise_failed or bypass_filters or bypass_echo
    if (mode == 1 or (live_failed and active == 1)) and requested_noise ~= 1 then
      set_capture_status (metadata, "bypass")
    else
      set_capture_status (metadata, degraded and "fallback" or "ready")
    end
    warm_retry_delay = 8
    warm_stall_retried = false
    if not degraded then fallback_retry_delay = FALLBACK_RETRY_CHECKS end
  else
    set_capture_status (metadata, "pending")
  end
end

local function reset_noise_fallbacks ()
  noise_fallback, stock_noise_failed, backup_noise_failed = false, false, false
end

local function reset_fallbacks ()
  ec_fallback, bypass_filters, bypass_echo = false, false, false
  reset_noise_fallbacks ()
end

local function restart_warm_probe ()
  local metadata = find_metadata ("filters")
  if not metadata then return end
  local generation = tonumber ((metadata:find (0, PROBE_RETRY_KEY))) or 0
  warm_retry_checks, warm_wait_checks = warm_retry_delay, 0
  warm_retry_delay = math.min (warm_retry_delay * 2, 120)
  metadata:set (0, PROBE_RETRY_KEY, "Spa:String", tostring (generation + 1))
end

local function fallback_retry_due (delay)
  local retry_at = route_tick + (delay or fallback_retry_delay)
  if fallback_retry_at == 0 or (delay and retry_at < fallback_retry_at) then fallback_retry_at = retry_at end
  if route_tick < fallback_retry_at then return false end
  fallback_retry_at = 0
  fallback_retry_delay = math.min (fallback_retry_delay * 2, 120)
  return true
end

local function refresh_frame_capture ()
  if not managers_ready or state.stream_count == 0 then return end
  local _, _, _, recording = recording_routes (read_defaults ())
  if recording ~= state.frame_capture then apply_all (recording) end
end

-- A surviving FL or FR keeps the policy peer intact, so an ordinary rescan
-- skips this link. Reactivate only this managed pair, once per surviving link.
local partial_link, partial_since
local function repair_live_channels (serial)
  if serial ~= partial_link then
    partial_link, partial_since = serial, route_tick
    return
  end
  if not serial or route_tick - partial_since ~= 2 then return end
  local source = Plugin.find ("standard-event-source")
  local om = source and source:call ("get-object-manager", "session-item")
  if not om then return end
  local capture = om:lookup { type = "SiLinkable", Constraint { "node.name", "=", BUILTIN_CAPTURE_LOOPBACK } }
  local live = om:lookup { type = "SiLinkable", Constraint { "node.name", "=", LIVE_SOURCE } }
  local link = capture and live and linking.lookupLink (capture.id, live.id)
  if not link then return end
  Log.warning ("frame-mic-diag level=warning event=route.retry reason=partial_live_channels")
  link:deactivate (Feature.SessionItem.ACTIVE)
  link:activate (Feature.SessionItem.ACTIVE)
end

local function watch_recording_route ()
  if state.stream_count == 0 and not state.keep_warm and not compat_stage and compat_retry_at == 0 then
    route_timer = false
    return false
  end
  route_tick = route_tick + 1
  local defaults = read_defaults ()
  local routes, ec_playback_linked, real_count, recording, health, muted, monitored, warm_input, pending, probe,
      upstream, prepared, on_public =
      recording_routes (defaults)
  if compat_stage and compat_stage.live_pair then
    local stage = compat_stage
    if not stage.committed and prepared then
      stage.committed, stage.deadline = true, route_tick + ROUTE_CONFIRM_CHECKS
      bypass_filters = false
      pin_target (stage, defaults, stage.loopback_id, stage.source)
      apply_all (recording)
      return true
    end
    local recovered = stage.committed and on_public and prepared
    if recovered or route_tick >= stage.deadline then
      local metadata = find_metadata ("filters")
      if metadata then metadata:set (0, COMPAT_REQUEST, "Spa:String", "") end
      compat_stage = nil
      bypass_filters = not recovered
      if recovered then
        -- Keep the verified public target after removing the shadow consumer.
        -- Another smart-filter rescan must not undo the handoff.
        compat_route = stage
      else
        restore_compat_target (stage)
      end
      apply_all (recording)
      return true
    end
  elseif compat_stage then
    local handed_off = on_public and prepared
    if compat_stage.committed and (handed_off or route_tick >= compat_stage.deadline) then
      local metadata = find_metadata ("filters")
      if metadata then metadata:set (0, COMPAT_REQUEST, "Spa:String", "") end
      local completed = compat_stage
      compat_stage = nil
      local previous_route = completed.previous_route
      completed.previous_route = nil
      if handed_off then
        -- Carry the original target through consecutive switches, so releasing
        -- this pin cannot restore a retired filter from the preceding switch.
        local public, previous_public = completed.public_target, previous_route and previous_route.public_target
        if previous_public and public.defaults == previous_public.defaults and public.id == previous_public.id and
            public.old_target == previous_public.target then
          public.old_target, public.old_type = previous_public.old_target, previous_public.old_type
        end
        restore_compat_filter (completed)
        restore_compat_target (previous_route)
      else
        compat_route, requested_noise = previous_route, completed.previous_mode
        compat_retry_at = route_tick + ROUTE_CONFIRM_CHECKS
        if completed.recovery then
          noise_fallback, stock_noise_failed, backup_noise_failed = table.unpack (completed.recovery)
        end
        restore_compat_target (completed)
      end
      apply_all (recording)
      return true
    elseif not compat_stage.committed and (prepared or route_tick >= compat_stage.deadline) then
      apply_all (recording)
      return true
    end
  elseif compat_retry_at > 0 and route_tick >= compat_retry_at then
    compat_retry_at = 0
    apply_all (recording)
    return true
  end
  local flow = health and health.status
  if not muted then muted_checks, muted_retry = 0, false end
  if recording ~= state.frame_capture then
    apply_all (recording)
    return true
  end
  verify_warm_route (routes, warm_input, probe, ec_playback_linked)
  repair_live_channels (state.keep_warm and not bypass_filters and selected_ns == LIVE_SOURCE and
      probe and probe.partial_live_link)
  local metadata = find_metadata ("filters")
  local can_probe_live = live_pair and metadata and metadata:find (0, LIVE_PREPARE_SUPPORT) == "1"
  local live_stalled = (live_metadata_int (metadata, LIVE_STATE) & LIVE_STALLED) ~= 0
  -- Start the first probe before the filter host's stall watchdog can restart it.
  local retry_delay = live_stalled and fallback_retry_delay == FALLBACK_RETRY_CHECKS and 1 or nil
  if bypass_filters and not compat_stage and can_probe_live and defaults and microphone_generation and
      (state.keep_warm or recording or pending) and fallback_retry_due (retry_delay) then
    -- The shadow consumer can verify the DSP even when the public input has no PCM.
    Log.notice ("frame-mic-diag level=notice event=route.retry reason=shared_capture_recovery")
    apply_all (recording, "live")
    return true
  end
  if not bypass_filters and selected_ns == LIVE_SOURCE and state.keep_warm and live_stalled then
    bypass_filters = true
    fallback_retry_at, fallback_retry_delay = 0, FALLBACK_RETRY_CHECKS
    Log.warning (("frame-mic-diag level=warning event=route.bypassed reason=live_dsp_stalled" ..
        " noise_requested=%d probe=%s"):format (requested_noise, probe and probe.status or "missing"))
    apply_all (recording)
    return true
  end
  if recording and real_count == 0 then
    -- Keep ownership through short relinks. A paused stream can be ignored
    -- for PCM checks, but its retained link still protects the warm policy.
    paused_checks = paused_checks + 1
    if paused_checks == 2 then apply_all (false) end
    return true
  end
  paused_checks = 0
  -- Count module startup independently of application capture lifetimes.
  -- A first recorder arriving during registration is not a filter failure.
  if state.keep_warm and microphone_generation and
      ((not live_pair and NS_FILTERS[requested_noise] and not noise_pair and not noise_fallback) or
       (requested_echo and not ec_pair and not ec_fallback)) then
    module_wait_checks = module_wait_checks + 1
    if module_wait_checks >= ROUTE_STARTUP_CHECKS then
      noise_fallback = noise_fallback or (NS_FILTERS[requested_noise] ~= nil and not noise_pair)
      ec_fallback = ec_fallback or (requested_echo and not ec_pair)
      Log.warning ("frame-mic-diag event=route.fallback reason=module_startup_timeout")
      apply_all (recording)
      return true
    end
  else
    module_wait_checks = 0
  end
  if warm_retry_checks > 0 then warm_retry_checks = warm_retry_checks - 1 end
  if state.keep_warm and microphone_generation then
    if warm_input and probe.status == "flowing" then
      warm_wait_checks = 0
    else
      warm_wait_checks = warm_wait_checks + 1
      if warm_wait_checks >= ROUTE_STARTUP_CHECKS and warm_retry_checks == 0 then
        Log.warning ("frame-mic-diag event=route.warm_timeout action=restart_probe")
        restart_warm_probe ()
        return true
      end
    end
  else
    warm_wait_checks = 0
  end
  if monitored == 0 then
    route_failures, stalled_checks = 0, 0
    return true
  end
  local paths = state.keep_warm and warm_input and { warm_input } or nil
  local echo_stage = not bypass_filters and (state.keep_warm or selected_ec) and echo_stage_for_route ()
  local noise_stage = not bypass_filters and (selected_ns or (state.keep_warm and policy_noise == 2 and valve_noise))
  local ec_ok = not echo_stage or ((not selected_ec or ec_playback_linked) and routes (echo_stage, false, paths))
  local ns_ok = not noise_stage or routes (noise_stage, false, paths)
  local route_ready = ec_ok and ns_ok and routes (nil, false, paths)
  if route_ready and flow == "stalled" then
    stalled_checks = stalled_checks + 1
    if stalled_checks == 2 or (state.keep_warm and stalled_checks > 2 and warm_retry_checks == 0) then
      -- Restart the warm consumer independently of the shared filter policy.
      local idle = not recording and not pending
      if health.warm and (not warm_stall_retried or not idle or bypass_filters) then
        if warm_retry_checks > 0 then return true end
        warm_stall_retried = true
        Log.warning ("frame-mic-diag event=route.pcm_stalled action=restart_probe")
        restart_warm_probe ()
      elseif state.keep_warm and not idle then
        -- The probe alone cannot establish that the game's own stream stalled.
        return true
      elseif echo_enabled and not bypass_echo and not bypass_filters then
        bypass_echo = true
        Log.warning ("frame-mic-diag event=route.pcm_stalled action=bypass_echo")
        apply_all ()
      elseif selected_ns == LIVE_SOURCE and requested_noise ~= 1 then
        if warm_retry_checks == 0 then restart_warm_probe () end
      elseif not bypass_filters then
        bypass_filters = true
        Log.warning ("frame-mic-diag event=route.pcm_stalled action=bypass_filters")
        apply_all ()
      else
        Log.warning ("frame-mic-diag event=route.unverified reason=no_pcm_on_bypass")
      end
    end
    return true
  end
  stalled_checks = 0
  local preferred_noise_available = live_pair or not NS_FILTERS[requested_noise] or noise_pair
  local can_probe_compat = metadata and metadata:find (0, COMPAT_SUPPORT) == "1"
  local retry_noise = not live_pair and not bypass_filters and requested_noise > 1 and preferred_noise_available and
      (noise_fallback or stock_noise_failed) and (not state.keep_warm or
          (route_ready and flow == "flowing" and (can_probe_compat or (not recording and not pending))))
  local retry_idle = route_ready and not recording and not pending and state.keep_warm and flow == "flowing" and
      preferred_noise_available and (not requested_echo or ec_pair) and
      (bypass_echo or ec_fallback or (bypass_filters and not can_probe_live))
  if not compat_stage and (retry_noise or retry_idle) then
    if fallback_retry_due () then
      if retry_noise and can_probe_compat and state.keep_warm then
        Log.notice ("frame-mic-diag event=route.retry reason=noise_recovery")
        apply_all (recording, "compat")
        return true
      elseif retry_noise then
        reset_noise_fallbacks ()
      else
        reset_fallbacks ()
      end
      Log.notice ("frame-mic-diag event=route.retry reason=" ..
          (retry_noise and "noise_recovery" or "warm_capture_idle"))
      apply_all (recording)
      return true
    end
  elseif state.keep_warm and not can_probe_live and not can_probe_compat and (recording or pending) then
    -- Older hosts cannot verify a candidate in parallel. Only retry after an
    -- idle window while they still supply the working fallback.
    fallback_retry_at = 0
  end
  if route_ready then
    route_failures = 0
    bypass_checks = 0
    local recoverable = bypass_filters or bypass_echo or stock_noise_failed or
        (noise_fallback and noise_pair) or (ec_fallback and ec_pair)
    -- The on-demand policy can recover during a system mute. A warm route
    -- must stay intact while a game can immediately resume its existing stream.
    if not state.keep_warm and muted and not muted_retry and recoverable and not compat_stage and
        not (bypass_filters and can_probe_live) then
      muted_checks = muted_checks + 1
      if muted_checks == 2 then
        muted_retry = true
        reset_fallbacks ()
        Log.notice ("frame-mic-diag event=route.retry reason=microphone_muted")
        apply_all ()
        return true
      end
    else
      muted_checks = 0
    end
    -- Only publish observations after inspecting at least one recording path.
    if real_count > 0 then
      -- Report the route of the actual recorders alongside the shared check.
      local noise_stage = not bypass_filters and (selected_ns or (policy_noise == 2 and valve_noise))
      local echo_stage = not bypass_filters and echo_stage_for_route ()
      local function stage_status (stage)
        if not stage then return "off" end
        if routes (stage, true) then return "linked" end
        return routes (stage) and "partial" or "unverified"
      end
      local capture_path = routes (nil, true) and "linked" or "partial"
      local noise_in_path, echo_in_path = stage_status (noise_stage), stage_status (echo_stage)
      local ec_reason = requested_echo and (not ec_pair and "nodes_unavailable" or ec_fallback and "link_failed")
      local ns_reason = requested_noise ~= policy_noise and
          (NS_FILTERS[requested_noise] and not noise_pair and "nodes_unavailable" or "link_failed")
      local diagnosis = table.concat ({ route_plan, requested_noise, tostring (requested_echo),
        real_count, capture_path, noise_in_path, echo_in_path, ec_reason or "none", ns_reason or "none" }, "/")
      if diagnosis ~= diagnosed_route then
        local degraded = ec_reason or ns_reason or bypass_filters or capture_path == "partial"
            or (noise_stage and noise_in_path ~= "linked") or (echo_stage and echo_in_path ~= "linked")
        local log = degraded and Log.warning or Log.notice
        log (("frame-mic-diag level=%s event=route.observed recorders=%d noise_requested=%d noise_policy=%d" ..
            " custom_noise=%s custom_ec=%s noise_fallback=%s ec_fallback=%s bypass=%s"
            .. " capture_path=%s noise_in_path=%s echo_in_path=%s noise_node_issue=%s ec_node_issue=%s"):format (
            degraded and "warning" or "notice", real_count, requested_noise, policy_noise, selected_ns or "none",
            tostring (not not selected_ec), ns_reason or "none", ec_reason or "none", tostring (bypass_filters),
            capture_path, noise_in_path, echo_in_path, missing_noise_node or "none", missing_ec_node or "none"))
        diagnosed_route = diagnosis
      end
    end
    if not tracker_ready then apply_all () end
  elseif bypass_filters then
    if bypass_checks < ROUTE_CONFIRM_CHECKS then
      bypass_checks = bypass_checks + 1
      if bypass_checks == ROUTE_CONFIRM_CHECKS then
        Log.warning (("frame-mic-diag level=warning event=route.unverified reason=bypass_did_not_reconnect recorders=%d")
            :format (monitored))
        diagnosed_route = nil
      end
    end
  else
    route_failures = route_failures + 1
    -- An active link from the requested EC to the denoiser (or loopback)
    -- proves both are registered. A missing mic input at that point breaks
    -- the entire path. Bypass only EC after the shorter link check.
    local echo_unlinked = not ec_ok and upstream == noise_input ()
    local starting = state.keep_warm and not echo_unlinked
    if route_failures >= (starting and ROUTE_STARTUP_CHECKS or ROUTE_CONFIRM_CHECKS) then
      if selected_ns == LIVE_SOURCE and requested_noise ~= 1 and ec_ok then
        -- A broken shared link is independent of an algorithm handoff. Keep the
        -- existing public node usable and retry its upstream route with backoff.
        bypass_filters = true
        Log.warning ("frame-mic-diag event=route.bypassed reason=live_capture_path_unlinked")
        apply_all (recording)
        return true
      end
      if not ec_ok or not ns_ok then
        -- A disconnected denoiser makes every upstream stage unreachable.
        -- Keep the private AEC unless its own path or reference failed.
        if not ec_ok and (not selected_ec or ns_ok or not ec_playback_linked or echo_unlinked) then
          if selected_ec then ec_fallback = true else bypass_echo = true end
        end
        if not ns_ok and not echo_unlinked then
          if selected_ns == LIVE_SOURCE then
            if requested_noise == 1 then bypass_filters = true end
          elseif stock_noise_failed then backup_noise_failed = true
          elseif selected_ns then noise_fallback = true
          else stock_noise_failed = true end
        end
        Log.warning (("frame-mic-diag level=warning event=route.fallback recorders=%d noise_requested=%d" ..
            " custom_noise=%s noise_link_ok=%s custom_ec=%s ec_link_ok=%s ec_reference_linked=%s"):format (
            monitored, requested_noise, selected_ns or "none", tostring (ns_ok), tostring (not not selected_ec), tostring (ec_ok),
            tostring (ec_playback_linked)))
      else
        bypass_filters = true
        bypass_checks = 0
        Log.warning (("frame-mic-diag level=warning event=route.bypassed reason=capture_path_unlinked recorders=%d")
            :format (monitored))
      end
      apply_all ()
    end
  end
  return true
end

apply_all = function (recording, recovery)
  if not managers_ready then return end
  policy_generation = policy_generation + 1
  local metadata = find_metadata ("filters")
  if tracker_ready and ready_metadata ~= metadata then
    tracker_ready, ready_metadata = false, nil
    Core.update_properties { ["frame-mic.tracker-ready"] = "false", ["frame-mic.capture-preflight"] = "false" }
  end
  if not metadata then
    order_overrides = {}
    if compat_stage ~= compat_route then restore_compat_target (compat_stage) end
    restore_compat_target (compat_stage and compat_stage.previous_route)
    restore_compat_target (compat_route)
    compat_stage, compat_route, compat_retry_at = nil, nil, 0
    warm_signature, warm_epoch, warm_links = nil, nil, {}
    return
  end
  local live_nodes = {}
  for node in audio_nodes:iterate () do
    local props = node_properties (node)
    local name = props and props ["node.name"]
    local generation = props and (props ["object.serial"] or props ["object.id"])
    if watched_nodes[name] and generation then
      live_nodes[name] = { generation = generation, id = props ["object.id"], state = node:get_state (),
        passive = props ["node.passive"] == "true", protocol = props ["frame-mic.live-noise.protocol"] }
    end
  end
  local defaults = read_defaults ()
  -- Keep the idle policy on demand until the filter process has published
  -- nodes. WirePlumber can then finish setting up native devices on its own.
  local host_present = live_nodes[SILENCE_SOURCE] ~= nil or live_nodes[LIVE_CAPTURE] ~= nil
  local warm_requested = Settings.get_boolean ("frame-mic.keep-warm")
  local keep_warm = host_present and warm_requested
  local was_recording = state.frame_capture
  local warmth_changed = state.keep_warm ~= keep_warm
  local pending = false
  local compat_upstream, compat_prepared, compat_previous_source, compat_previous_capture
  if state.stream_count > 0 or (keep_warm and metadata:find (0, COMPAT_SUPPORT) == "1") then
    local _, _, _, in_use, _, _, _, _, starting, _, upstream, prepared, _, public_input, old_capture = recording_routes (defaults)
    if recording == nil then recording = in_use end
    pending = keep_warm and starting
    compat_upstream, compat_prepared, compat_previous_source = upstream, prepared, public_input
    compat_previous_capture = old_capture
  end
  recording = not not recording
  local capture_ended = was_recording and not recording
  state.frame_capture = recording
  state.keep_warm = keep_warm
  local expected = not tracker_ready and {} or nil
  local has_capture_filter = false
  local configured = noise_mode ()
  -- Software algorithms switch inside the shared filter. SteamOS RNN and
  -- hosts without live switching need a handoff between PipeWire sources.
  local next_live_pair = live_nodes[LIVE_SOURCE] and live_nodes[LIVE_SOURCE].protocol == "2"
      and node_generation (live_nodes, { LIVE_SOURCE, LIVE_CAPTURE }) or nil
  local trial = not next_live_pair and trial_mode ~= 0 and Settings.get_int (NOISE_KEY) == trial_base
  local mode = trial and trial_mode or configured
  local previous = requested_noise or configured
  if trial and applied_trial ~= trial_generation then
    applied_trial = trial_generation
    if (not keep_warm or (not recording and not pending)) and (mode ~= previous or mode == configured) then
      reset_fallbacks ()
    end
  end
  local loopback = live_nodes[BUILTIN_CAPTURE_LOOPBACK]
  if compat_stage and compat_stage.live_pair and (compat_stage.live_pair ~= next_live_pair or mode == 2 or
      not loopback or loopback.generation ~= compat_stage.loopback_generation) then
    metadata:set (0, COMPAT_REQUEST, "Spa:String", "")
    restore_compat_target (compat_stage)
    compat_stage = nil
  end
  if (next_live_pair and compat_stage and not compat_stage.live_pair and
      compat_stage.source ~= LIVE_SOURCE and compat_stage.source ~= COMPAT_VALVE.source) or
      (compat_stage and not compat_stage.live_pair and not compat_stage.committed and compat_stage.mode ~= mode) then
    metadata:set (0, COMPAT_REQUEST, "Spa:String", "")
    restore_compat_target (compat_stage.previous_route)
    compat_stage.previous_route = nil
    if compat_stage ~= compat_route then restore_compat_target (compat_stage) end
    compat_stage, compat_retry_at = nil, 0
  end
  -- The AEC reference is wired to the built-in speaker. A Bluetooth or USB
  -- playback route must not depend on that device running.
  local speaker_output = state.sink == "" or state.sink:match ("HiFi__Speaker__sink$") ~= nil
  local echo = speaker_output and Settings.get_boolean (ECHO_KEY)
  -- A game may keep capture open for its entire lifetime. Apply both
  -- switches (including a return to speakers) to that same session.
  local gain = Settings.get_boolean (GAIN_KEY)
  if gain ~= nil then gain_off = not gain end
  local ec = echo and gain_off
  -- A probe that passed on the old input cannot confirm the new one.
  local echo_changed = echo ~= echo_enabled or ec ~= requested_echo
  if echo_changed then compat_prepared = false end
  if compat_route and compat_route.live_pair then
    if bypass_filters or compat_route.live_pair ~= next_live_pair or not loopback or
        compat_route.loopback_generation ~= loopback.generation then
      restore_compat_target (compat_route)
      compat_route = nil
    end
  elseif bypass_filters then
    restore_compat_target (compat_route)
    compat_route = nil
  end
  local deferred = 0
  if compat_stage and not compat_stage.live_pair and compat_stage.committed and mode ~= compat_stage.mode then
    deferred, mode = mode, compat_stage.mode
  end
  -- SteamOS RNN belongs to the system DSP. Stage its native node in
  -- parallel with the shared software filters, in either direction.
  local candidate = mode == 2 and COMPAT_VALVE or not next_live_pair and NS_FILTERS[mode]
      or next_live_pair and previous == 2 and SHARED_FILTER
  local can_stage = compat_upstream and compat_upstream ~= SILENCE_SOURCE and
      (policy_noise == 1 or selected_ns or policy_noise == 2)
  local can_probe_compat = metadata:find (0, COMPAT_SUPPORT) == "1"
  local recover_compat = recovery == "compat" or (compat_stage and compat_stage.recovery)
  if candidate and (mode ~= previous or recover_compat) and not bypass_filters and (compat_stage or can_stage) and
      can_probe_compat and not (compat_stage and compat_stage.committed) then
    if compat_stage and compat_prepared then
      compat_stage.previous_route = compat_route
      compat_route = compat_stage
      compat_stage.committed, compat_stage.deadline = true, route_tick + ROUTE_CONFIRM_CHECKS
      compat_stage.public_target = {}
      pin_target (compat_stage.public_target, defaults, loopback and loopback.id, compat_stage.source)
      if recover_compat then reset_noise_fallbacks () end
    else
      if compat_stage and route_tick >= compat_stage.deadline then
        metadata:set (0, COMPAT_REQUEST, "Spa:String", "")
        restore_compat_target (compat_stage)
        compat_stage, compat_retry_at = nil, route_tick + ROUTE_CONFIRM_CHECKS
      elseif not compat_stage and route_tick >= compat_retry_at and
          node_generation (live_nodes, { candidate.source, candidate.capture }) then
        compat_generation = compat_generation + 1
        compat_stage = { mode = mode, source = candidate.source, capture = candidate.capture, upstream = compat_upstream,
          previous_source = compat_previous_source, previous_capture = compat_previous_capture, previous_mode = previous,
          recovery = recover_compat and { noise_fallback, stock_noise_failed, backup_noise_failed },
          epoch = ("%s/%d"):format (candidate == SHARED_FILTER and "L" or mode, compat_generation),
          deadline = route_tick + 12 }
        -- Keep the staged node out of WirePlumber's automatic filter order.
        -- The probe explicitly targets its output and its capture is pinned.
        local source_id = live_nodes[candidate.source].id
        if source_id then
          compat_stage.filters, compat_stage.source_id = metadata, source_id
          compat_stage.old_smart, compat_stage.old_smart_type = metadata:find (source_id, "filter.smart")
          metadata:set (source_id, "filter.smart", "Spa:String:JSON", "false")
        end
        pin_target (compat_stage, defaults, live_nodes[candidate.capture].id, compat_upstream)
        metadata:set (0, COMPAT_REQUEST, "Spa:String", compat_stage.epoch)
      end
      deferred, mode = mode, previous
    end
  end
  local effective_live_pair = mode ~= 2 and next_live_pair or nil
  local live_changed = live_pair ~= effective_live_pair
  live_pair = effective_live_pair
  if Settings.get_int (DEFERRED_KEY) ~= deferred then Settings.set (DEFERRED_KEY, Json.Int (deferred)) end
  local keep_live_bypass = bypass_filters and live_pair and metadata:find (0, LIVE_PREPARE_SUPPORT) == "1"
  -- A user selection has a four-second verification window. Don't leave a
  -- new request behind the failed mode's (up to 30 s) background retry.
  if keep_live_bypass and mode ~= requested_noise then
    fallback_retry_at, fallback_retry_delay = route_tick + 1, FALLBACK_RETRY_CHECKS
    if compat_stage and compat_stage.live_pair and not compat_stage.committed then
      compat_stage.deadline = route_tick + 12
    end
  end
  local filter = not live_pair and NS_FILTERS[mode] or nil
  local selection_changed = live_changed or (not live_pair and mode ~= requested_noise)
      or echo_changed
  if warmth_changed or selection_changed then
    warm_stall_retried = false
    warm_wait_checks, warm_retry_checks = 0, 0
    warm_retry_delay = 8
    module_wait_checks = 0
  end
  if (capture_ended and not keep_warm) or (warmth_changed and not recording) or selection_changed then
    reset_fallbacks ()
    fallback_retry_at, fallback_retry_delay = 0, FALLBACK_RETRY_CHECKS
  end
  requested_noise, requested_echo, echo_enabled = mode, ec, echo
  missing_ec_node, missing_noise_node = nil, nil
  local previous_ec, previous_noise = ec_pair, noise_pair
  local microphone = node_generation (live_nodes, BUILTIN_INPUT_NODES)
  if microphone and microphone ~= microphone_generation then
    warm_stall_retried = false
    warm_wait_checks, warm_retry_checks, warm_retry_delay = 0, 0, 8
    if not recording then reset_fallbacks () end
  end
  microphone_generation = microphone
  ec_pair, noise_pair = nil, nil
  if ec then ec_pair, missing_ec_node = node_generation (live_nodes, OWN_EC_NODES) end
  if filter then
    noise_pair, missing_noise_node = node_generation (live_nodes, { filter.source, filter.capture })
  end
  if noise_fallback and noise_pair and noise_pair ~= previous_noise and not (keep_warm and can_probe_compat and can_stage) then
    reset_noise_fallbacks ()
    fallback_retry_at, fallback_retry_delay = 0, FALLBACK_RETRY_CHECKS
  end
  -- Keep a second denoising option available if the built-in RNN fails.
  -- A failed FFT-Legacy selection must not fall back to itself.
  local backup_pair
  if keep_warm and mode ~= FFT_LEGACY and stock_noise_failed and
      (policy_noise ~= 1 or (not recording and not pending)) then
    local backup = NS_FILTERS[FFT_LEGACY]
    backup_pair = node_generation (live_nodes, { backup.source, backup.capture })
  end
  if not recording then
    frame_recorders = {}
    diagnosed_route = nil
    paused_checks = 0
    if not pending and ((ec_pair and ec_pair ~= previous_ec) or
        (noise_pair and noise_pair ~= previous_noise and not (keep_warm and can_probe_compat and can_stage))) then
      reset_fallbacks ()
      fallback_retry_at, fallback_retry_delay = 0, FALLBACK_RETRY_CHECKS
    end
  end
  if keep_warm then
    if missing_ec_node and missing_ec_node:match (":error$") then ec_fallback = true end
    if missing_noise_node and missing_noise_node:match (":error$") then noise_fallback = true end
  elseif recording or pending then
    ec_fallback = ec_fallback or (ec and not ec_pair)
    noise_fallback = noise_fallback or (filter ~= nil and not noise_pair)
  end
  if keep_live_bypass then bypass_filters = true end
  if recovery == "live" and keep_live_bypass and defaults and loopback then
    -- Hold the bypass until the shadow consumer verifies the requested DSP and PCM.
    local source = compat_previous_source
    if not source or source == LIVE_SOURCE or source == SILENCE_SOURCE then source = BUILTIN_SOURCE end
    compat_generation = compat_generation + 1
    compat_stage = { live_pair = live_pair, source = LIVE_SOURCE, previous_source = source,
      loopback_id = loopback.id, loopback_generation = loopback.generation,
      epoch = ("L/%d"):format (compat_generation), deadline = route_tick + 12 }
    metadata:set (0, COMPAT_REQUEST, "Spa:String", compat_stage.epoch)
  end
  -- Keep the device running while optional modules register. Verify the
  -- effective path separately, once all of its stages are linked.
  local can_warm = keep_warm and microphone
  local expect_warm = warm_requested and microphone
  local preparing_live = compat_stage and compat_stage.live_pair
  local filters_on = not bypass_filters or preparing_live
  local processing = recording or can_warm or preparing_live
  if filter and (noise_fallback or (not keep_warm and not noise_pair)) then mode = 2 end
  local applied_pair = noise_pair
  if not live_pair and mode == 2 and stock_noise_failed then
    mode = backup_pair and not backup_noise_failed and FFT_LEGACY or 1
    applied_pair = backup_pair
  end
  policy_noise = mode
  selected_ec = filters_on and not bypass_echo and ec_pair and not ec_fallback
  selected_ns = filters_on and (live_pair and LIVE_SOURCE
      or applied_pair and NS_FILTERS[mode] and NS_FILTERS[mode].source) or nil
  selected_source_generation = selected_ns and live_nodes[selected_ns].generation
  if compat_stage or compat_route then
    local input = noise_input ()
    if input == "eq_source" and not live_nodes[input] then input = BUILTIN_SOURCE end
    refresh_stage_input (compat_stage, input)
    refresh_stage_input (compat_route, input)
    refresh_stage_input (compat_stage and compat_stage.previous_route, input)
  end
  if compat_route and compat_route.source ~= selected_ns and
      not (policy_noise == 2 and compat_route.source == COMPAT_VALVE.source) then
    restore_compat_target (compat_route)
    compat_route = nil
  end
  local passive_capture = {}
  if filter or selected_ns then
    local function prepare (source, capture)
      local node = live_nodes[capture]
      passive_capture[source] = node and node.passive and node.state ~= "error"
    end
    -- Keep the passive capture filters linked and ordered across recorder starts.
    -- AEC's playback sink stays on demand because speaker playback can wake its mic.
    prepare ("eq_source", "eq_capture")
    if selected_ns then prepare (selected_ns, capture_for_source (selected_ns)) end
    if mode == 2 then prepare ("ns_source", "ns_capture") end
    if echo and not bypass_echo then
      if selected_ec then prepare (OWN_EC_SOURCE, "frame_mic_ec_capture")
      elseif not gain_off then prepare ("echo_cancel_source", "echo_cancel_capture") end
    end
  end
  local plan = table.concat ({ tostring(microphone), tostring(selected_ec and ec_pair or false),
    tostring(selected_ns and (live_pair or applied_pair) or false), tostring(live_pair and "live" or mode), tostring(bypass_filters),
    tostring(echo and not bypass_echo), tostring(ec_fallback), tostring(noise_fallback),
    tostring(not not can_warm), tostring(not not expect_warm) }, "/")
  if plan ~= route_plan or (capture_ended and not keep_warm) or warmth_changed or metadata:find (0, EPOCH_KEY) == nil then
    route_plan, route_failures = plan, 0
    stalled_checks = 0
    bypass_checks = 0
    fallback_retry_at = 0
    warm_signature, warm_epoch, warm_links = nil, nil, {}
    set_warm_epoch (metadata, expect_warm and "pending" or "disabled")
    set_capture_status (metadata, expect_warm and "pending" or "disabled")
  end
  if (state.stream_count > 0 or keep_warm) and not route_timer then
    route_timer = true
    Core.timeout_add (250, watch_recording_route)
  end
  local live_filters, fallback = {}, false
  for node in filters_om:iterate () do
    local props = node_properties (node)
    local name, id = props and props ["node.name"], props and props ["object.id"]
    if id and managed_filter (name) then live_filters[id] = { name = name, props = props } end
    fallback = fallback or name == "echo_cancel_fallback_source"
  end
  for id in pairs (order_overrides) do
    if not live_filters[id] then order_overrides[id] = nil end
  end
  local enable = {}
  for id, entry in pairs (live_filters) do
    local name = entry.name
    local enabled = node_enabled (name, mode, fallback, passive_capture, processing)
    -- The loopback selects the prepared source directly while its old input
    -- remains available. Retire the old filter after observing the new link.
    enabled = enabled or (compat_stage and (name == compat_stage.source or name == compat_stage.previous_source))
    if gain_off and stock_gain[name] then enabled = false end
    if enabled then
      enable[#enable + 1] = id
    else
      set_disabled (metadata, id, "true")
    end
    if expected then
      expected[id] = enabled and "false" or "true"
      has_capture_filter = has_capture_filter or name == "echo_cancel_source" or name == "dsp_source"
    end
  end
  local noise_name = selected_ns and (live_pair and LIVE_FILTER or NS_FILTERS[mode].name)
  for _, entry in pairs (live_filters) do
    local name = entry.name
    if VALVE_CAPTURE_STAGES[name] then
      local enabled = node_enabled (name, mode, fallback, passive_capture, processing)
      put_own_filters (metadata, entry.props, name, enabled and noise_name, enabled and selected_ec)
    end
  end
  for _, id in ipairs (enable) do
    set_disabled (metadata, id, "false")
  end
  local warm_value = can_warm and "true" or "false"
  local live_in_path = not bypass_filters and selected_ns == LIVE_SOURCE and "true" or "false"
  if metadata:find (0, LIVE_IN_PATH) ~= live_in_path then
    metadata:set (0, LIVE_IN_PATH, "Spa:String:JSON", live_in_path)
  end
  local dsp_mode = requested_noise
  if requested_noise == 2 then
    -- Keep the old algorithm until the public link has moved to ns_source.
    -- On the return trip, prepare the requested software DSP on the probe.
    dsp_mode = compat_stage and (compat_stage.source == LIVE_SOURCE and compat_stage.mode
        or compat_stage.previous_mode) or 1
    if dsp_mode == 2 then dsp_mode = 1 end
  end
  local live_request = live_metadata_int (metadata, LIVE_REQUEST)
  if next_live_pair ~= live_request_pair or metadata ~= live_request_metadata or (live_request >> 3) == 0
      or (live_request & 7) ~= dsp_mode then
    local generation = ((live_request >> 3) % 0xffffffff) + 1
    live_request_metadata, live_request_pair = metadata, next_live_pair
    metadata:set (0, LIVE_REQUEST, "Spa:String", tostring ((generation << 3) | dsp_mode))
    if keep_warm and live_pair then set_capture_status (metadata, "switching") end
  end
  if metadata:find (0, WARM_KEY) ~= warm_value then
    metadata:set (0, WARM_KEY, "Spa:String:JSON", warm_value)
  end
  if has_capture_filter then
    -- PipeWire と同期してから、書いた値をノードごとに読み返す。
    local generation = policy_generation
    Core.sync (function (error)
      if error or tracker_ready or generation ~= policy_generation or find_metadata ("filters") ~= metadata then return end
      for node_id, disabled in pairs (expected) do
        if metadata:find (node_id, "filter.smart.disabled") ~= disabled then return end
      end
      Core.update_properties { ["frame-mic.tracker-ready"] = "true", ["frame-mic.capture-preflight"] = "true",
        ["frame-mic.capture-protected"] = "true", ["frame-mic.native-rnn"] = "true" }
      tracker_ready, ready_metadata = true, metadata
      Log.notice ("frame-mic-diag level=notice event=tracker.ready stage=metadata_readback")
    end)
  end
end

local graph_dirty = false
local function mark_graph_dirty ()
  graph_dirty = true
  policy_generation = policy_generation + 1
end
local function apply_graph_changes ()
  if not graph_dirty then return end
  graph_dirty = false
  apply_all ()
end

local function watch_filter_node (_, node)
  local props = node_properties (node)
  local name = props and props ["node.name"]
  if not watched_nodes[name] then return end
  -- This stream belongs to WirePlumber and survives a filter-host restart.
  -- A rejected PortConfig can leave it in error. Release its failed format
  -- before asking policy to link it again, without touching a healthy mic.
  local reset_pending = false
  local function recover_loopback (stream)
    if name ~= BUILTIN_CAPTURE_LOOPBACK or reset_pending then return end
    reset_pending = true
    Core.timeout_add (250, function ()
      reset_pending = false
      if not node_properties (stream) or stream:get_state () ~= "error" then return false end
      Log.warning ("frame-mic-diag level=warning event=route.retry reason=loopback_error")
      stream:send_command ("Suspend")
      Core.sync (function (err)
        if err or not node_properties (stream) then return end
        local source = Plugin.find ("standard-event-source")
        if source then source:call ("schedule-rescan", "linking") end
      end)
      return false
    end)
  end
  if node:get_state () == "error" then recover_loopback (node) end
  node:connect ("state-changed", function (stream, old, new)
    if new == "error" then recover_loopback (stream) end
    if old == "error" or new == "error" then apply_all () end
  end)
  mark_graph_dirty ()
end
audio_nodes:connect ("object-added", watch_filter_node)
-- Proxies may already have lost their info during removal. Reconcile the
-- remaining objects after the manager has processed the graph changes.
audio_nodes:connect ("object-removed", mark_graph_dirty)
audio_nodes:connect ("objects-changed", apply_graph_changes)
for _, manager in ipairs ({ filters_om, metadata_om }) do
  manager:connect ("object-added", mark_graph_dirty)
  manager:connect ("object-removed", mark_graph_dirty)
  manager:connect ("objects-changed", apply_graph_changes)
end

local subscription = Settings.subscribe ("frame-mic.*", function (_, key)
  if key == DEFERRED_KEY then return end
  local requested = Settings.get_int (TRIAL_KEY)
  if requested ~= trial_mode then
    trial_mode, trial_base = requested, Settings.get_int (NOISE_KEY)
    trial_generation = trial_generation + 1
    if requested ~= 0 then
      local generation = trial_generation
      -- The panel may exit after requesting a trial. Its saved mode stays authoritative.
      Core.timeout_add (1500, function ()
        if generation == trial_generation then Settings.reset (TRIAL_KEY) end
        return false
      end)
    end
  end
  apply_all ()
end)
assert (subscription and subscription ~= 0, "Frame Mic Tuner settings are unavailable")

SimpleEventHook {
  name = "frame-mic-loopback-mute",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "node-params-changed" },
      Constraint { "event.subject.param-id", "=", "Props" },
      Constraint { "node.name", "=", BUILTIN_SOURCE_LOOPBACK },
    },
  },
  execute = function (event)
    local node = event:get_subject ()
    local props = node_properties (node)
    muted_loopback = nil
    if not props then return end
    for param in node:iterate_params ("Props") do
      local pod = param:parse ()
      local values = type (pod) == "table" and (pod.properties or pod)
      if values and values.mute == true then
        muted_loopback = props ["object.serial"] or props ["object.id"]
        break
      end
    end
    if not muted_loopback then muted_checks, muted_retry = 0, false end
  end
}:register ()

SimpleEventHook {
  name = "frame-mic-defaults-changed",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "metadata-changed" },
      Constraint { "metadata.name", "=", "default" },
    Constraint { "event.subject.key", "c", "default.audio.source", "default.audio.sink", "target.object", "target.node" },
    }
  },
  execute = function (event)
    apply_all ()
  end
}:register ()

-- Track recording nodes by their live properties, including apps that were
-- already recording when the tracker came up.
local streams_om = ObjectManager {
  Interest {
    type = "node",
    Constraint { "media.class", "=", "Stream/Input/Audio", type = "pw" },
  }
}
streams_om:connect ("object-added", function (_, node)
  local props = node_properties (node)
  if props and props ["node.virtual"] ~= "true" then
    node:connect ("state-changed", refresh_frame_capture)
  end
end)
links_om:connect ("object-removed", function (_, link)
  -- Compare live proxy identities without reading properties after removal.
  -- Separate Lua wrappers for the same GObject compare equal via ==.
  local warm = false
  for _, proxy in pairs (warm_links) do
    if proxy == link then warm = true; break end
  end
  if not warm then return end
  warm_signature, warm_epoch, warm_links = nil, nil, {}
  local metadata = find_metadata ("filters")
  set_warm_epoch (metadata, "pending")
  set_capture_status (metadata, "pending")
end)
links_om:connect ("objects-changed", refresh_frame_capture)

local function read_streams ()
  local count = 0
  for node in streams_om:iterate () do
    local props = node_properties (node)
    if props and props ["node.virtual"] ~= "true" then
      count = count + 1
    end
  end
  local changed = (count > 0) ~= (state.stream_count > 0)
  state.stream_count = count
  if changed then apply_all () end
end
streams_om:connect ("objects-changed", read_streams)

local pending_managers = 5
for _, manager in ipairs ({ filters_om, metadata_om, streams_om, audio_nodes, links_om }) do
  manager:connect ("installed", function ()
    pending_managers = pending_managers - 1
    if pending_managers == 0 then
      managers_ready = true
      read_streams ()
      apply_all ()
    end
  end)
  manager:activate ()
end
