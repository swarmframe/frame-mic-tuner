-- SPDX-License-Identifier: MIT
-- Steam Frame のマイクのフィルターを、設定に合わせてオン・オフする WirePlumber スクリプト。
-- Valve の /etc/wireplumber/scripts/microphone-tracker.lua の代わりに動く（元のファイルは書き換えない）。
--
-- 元のスクリプトと同じく、マイクを使うアプリがいる間だけフィルターを有効にする。
-- 元と違うところ:
-- - エコー除去とノイズ除去を、それぞれ WirePlumber の設定で切れる（ノイズ除去は出力によらず設定どおり。
--   Valve は Frame のスピーカーのときだけ入れる）
--     wpctl settings --save frame-mic.echo-cancel false       # エコー除去を切る（すぐ反映・再起動後も残る）
--     wpctl settings --save frame-mic.noise-suppression true  # ノイズ除去を入れる
--     wpctl settings --save frame-mic.auto-gain false         # エコー除去の自動音量調整を切る
--   設定を変えると、使用中のマイクにもその場で反映する（PipeWire の再起動は要らない）
-- - 既定のマイクが Frame の内蔵マイクでないときは、何も入れない（Valve はそのマイクにエコー除去の予備を入れる）
-- - エコー除去は、出力によらず本体（echo_cancel_*）だけを使い、予備（echo_cancel_fallback_*、SteamOS 20261015 から）は
--   使わない。Valve は Frame のスピーカー以外の出力で予備を使い、その消す音の側を今の出力の手前に入れるが、
--   USB-C のドングルではそこから出力へのつながりが動き出せず、音が全部出なくなった（0.3.4）。予備のマイクの側だけを
--   使うと、消す音の側が動かないのでマイクが無音になる。本体の消す音の側は Frame のスピーカーの手前に入る
--   （20261015 より前と同じ）。本体と予備を両方入れると、自動音量調整が 2 回かかってマイクの声が大きくなりすぎる
-- エコー除去の予備が無い SteamOS（20261015 より前）では、0.3.3 までと同じく、名前の頭で見分けて全部の段を入れる
-- （そのころの Valve の tracker も、マイクを使うアプリがいれば全部入れていた）
-- - 「一定の雑音を消す」（Frame Mic Tuner のノイズ除去。frame-mic-denoise.conf を別プロセスで動かす）も、
--   frame-mic.noise-mode で切り替える。並びはいつもアプリ寄りの最後（エコー除去・Valve のノイズ除去の後ろ）。
--   WirePlumber は新しく来たフィルターを、ほかのフィルターの filter.smart.after に名前が無いかぎりマイク寄りに置くので、
--   Valve のマイクのフィルターの after に名前を足す（filters メタデータ。Valve の設定ファイルは書き換えない）
-- - 自動音量調整（frame-mic.auto-gain）: Valve のエコー除去には WebRTC の自動音量調整が入っていて、PipeWire の
--   起動中は切れない。オフにすると、同じ別プロセスの自動音量調整なしのエコー除去（frame_mic_ec_*）を Valve の
--   本体の代わりに入れる（並びは本体と同じ EQ のアプリ寄り。EQ の after に名前を足す）。そのプロセスが動いて
--   いないときは、エコー除去が無くならないよう Valve の本体を使う

local BUILTIN_SOURCE = "alsa_input.platform-sound.HiFi__Mic__source"
local BUILTIN_SOURCE_LOOPBACK = "alsa_loopback_device." .. BUILTIN_SOURCE
local BUILTIN_CAPTURE_LOOPBACK = "alsa_loopback_stream." .. BUILTIN_SOURCE
-- 「一定の雑音を消す」のノードと smart filter の名前（contrib/denoise/frame-mic-denoise.conf）
local NS_FILTERS = {
  [3] = { source = "frame_mic_denoise_source", capture = "frame_mic_denoise_capture", name = "frame-mic-tuner-denoise" },
  [4] = { source = "frame_mic_fft_v2_source", capture = "frame_mic_fft_v2_capture", name = "frame-mic-tuner-fft-v2" },
  [5] = { source = "frame_mic_xiphrnn_source", capture = "frame_mic_xiphrnn_capture", name = "frame-mic-tuner-xiphrnn" },
}
local ns_modes = {}
local own_filters = {}
local watched_nodes = {}
for mode, filter in pairs (NS_FILTERS) do
  ns_modes[filter.source] = mode
  own_filters[filter.name] = true
  watched_nodes[filter.capture] = true
  watched_nodes[filter.source] = true
end

local NOISE_KEY = "frame-mic.noise-mode"
local TRIAL_KEY = "frame-mic.noise-trial"
local function noise_mode ()
  local mode = Settings.get_int (NOISE_KEY)
  if mode > 0 then return mode end
  if Settings.get_boolean ("frame-mic.steady-noise") then return 3 end
  return Settings.get_boolean ("frame-mic.noise-suppression") and 2 or 1
end
-- 自動音量調整なしのエコー除去のノードと、マイク側の smart filter の名前（同じファイル）
local OWN_EC_SOURCE = "frame_mic_ec_source"
local OWN_EC_SINK = "frame_mic_ec_sink"
local OWN_EC_PLAYBACK = "frame_mic_ec_filter_chain_playback"
local OWN_EC_NODES = { OWN_EC_SOURCE, OWN_EC_SINK, "frame_mic_ec_capture", OWN_EC_PLAYBACK }
for _, name in ipairs (OWN_EC_NODES) do
  watched_nodes[name] = true
end
local OWN_EC_FILTER = "frame-mic-tuner-ec-source"
local ECHO_KEY = "frame-mic.echo-cancel"
local GAIN_KEY = "frame-mic.auto-gain"

local state = {
  stream_count = 0,
  source = "",  -- 既定のマイク（default.audio.source の名前）
}
local tracker_ready = false
local managers_ready = false
local route_ready = false
local route_timer = false
local route_plan = nil
local route_failures = 0
local ROUTE_CONFIRM_CHECKS = 4
local bypass_filters = false
local bypass_retry_recorders
local bypass_ready_checks = 0
local ec_pair = nil
local ec_fallback = false
local noise_pair = nil
local noise_fallback = false
local noise_retry_used = false
local noise_ready_checks = 0
local trial_mode, trial_base, trial_generation = 0, 0, 0
local frame_recorders = {}
local selected_ec, selected_ns
local requested_noise, policy_noise, requested_echo
local echo_enabled
local missing_ec_node, missing_noise_node
local diagnosed_plan, diagnosed_noise, diagnosed_echo
local bypass_checks = 0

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

-- 既定のマイクが Frame の内蔵マイク（Valve のループバックのラッパー）か
local function builtin_source ()
  return state.source == BUILTIN_SOURCE_LOOPBACK
end

-- エコー除去の予備があるか（SteamOS 20261015 から）
local function has_fallback ()
  return filters_om:lookup { Constraint { "node.name", "=", "echo_cancel_fallback_source" } } ~= nil
end

-- エコー除去に、自動音量調整なしの方（frame_mic_ec_*）を使うか: 自動音量調整がオフで、そのノードがあるとき
-- （frame-mic-tuner-denoise.service が止まっていれば、Valve の本体のまま）。設定が無いとき（nil）はオンとして扱う
local function valve_ec_use ()
  return builtin_source () and not selected_ec
end

local function own_ec_use ()
  return builtin_source () and selected_ec
end

-- 予備があるときの段ごとの決まり。use = 今の既定のマイクでこの段を入れるか、key = 切れる設定。
-- ここに無いフィルター（エコー除去の予備）は入れない
local RULES = {
  eq_source = { use = builtin_source },
  echo_cancel_source = { use = valve_ec_use, key = ECHO_KEY },
  echo_cancel_sink = { use = valve_ec_use, key = ECHO_KEY },
  [OWN_EC_SOURCE] = { use = own_ec_use, key = ECHO_KEY },
  [OWN_EC_SINK] = { use = own_ec_use, key = ECHO_KEY },
}

-- 予備が無いときの決まり（0.3.3 まで）: ノード名の頭から、どの設定でオン・オフするかを決める
-- 戻り値: 設定のキー（nil なら常にマイクの使用状況だけで決める。EQ など）と、ほかに要る条件（nil なら無し）
local function legacy_rule_for (name)
  if name == OWN_EC_SOURCE or name == OWN_EC_SINK then
    return ECHO_KEY, function () return selected_ec end
  end
  if name:find ("^echo_cancel") then
    return ECHO_KEY, function () return not selected_ec end
  end
  return nil, nil
end

-- Valve のマイク側のフィルター（Audio/Source）の filter.smart.after に、こちらのフィルターの名前を足す:
-- 「一定の雑音を消す」はすべてに（アプリ寄りの最後に置く）、自動音量調整なしのエコー除去は EQ に（Valve の
-- エコー除去と同じく EQ のアプリ寄りに置く）。足した値がもう書いてあれば何もしない（書くたびに WirePlumber が
-- つなぎ直すので）
local function put_own_filters (metadata, node)
  local name = node.properties ["node.name"] or ""
  if ns_modes[name] or node.properties ["media.class"] ~= "Audio/Source" then
    return
  end
  local add = {}
  for mode = 3, 5 do
    table.insert (add, NS_FILTERS[mode].name)
  end
  if name == "eq_source" then
    table.insert (add, OWN_EC_FILTER)
  end
  local node_id = node.properties ["object.id"]
  local names = {}
  local original = node.properties ["filter.smart.after"]
  if type (original) == "string" then
    local parsed = Json.Raw (original):parse ()
    if type (parsed) == "table" then
      for _, v in ipairs (parsed) do
        if type (v) == "string" and not own_filters[v] and v ~= OWN_EC_FILTER then
          table.insert (names, v)
        end
      end
    end
  end
  for _, v in ipairs (add) do
    table.insert (names, v)
  end
  local quoted = {}
  for _, v in ipairs (names) do
    table.insert (quoted, '"' .. v .. '"')
  end
  local value = "[ " .. table.concat (quoted, ", ") .. " ]"
  if metadata:find (node_id, "filter.smart.after") ~= value then
    metadata:set (node_id, "filter.smart.after", "Spa:String:JSON", value)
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
  local defaults = metadata_om:lookup { Constraint { "metadata.name", "=", "default" } }
  if defaults == nil then
    return
  end
  local source = default_name (defaults, "default.audio.source")
  -- 内蔵マイクのループバックがまだできていない間は、前の値のまま（Valve と同じ）
  if source == BUILTIN_SOURCE then
    return
  end
  state.source = source
end

-- 1 つのフィルターを今の状態に合わせる
local function node_enabled (name, mode, fallback)
  if state.stream_count == 0 or bypass_filters then return false end
  if ns_modes[name] then
    return builtin_source () and mode == ns_modes[name]
  end
  if name == "ns_source" then
    return mode == 2 and (not fallback or builtin_source ())
  end
  if not fallback and (name:find ("^ns_") or name:find ("^dsp_")) then
    return mode == 2
  end
  if fallback then
    local rule = RULES[name]
    return rule ~= nil and rule.use () and (rule.key == nil or Settings.get_boolean (rule.key))
  end
  local key, extra = legacy_rule_for (name)
  return (key == nil or Settings.get_boolean (key)) and (extra == nil or extra ())
end

local function set_disabled (metadata, id, value)
  if metadata:find (id, "filter.smart.disabled") ~= value then
    metadata:set (id, "filter.smart.disabled", "Spa:String:JSON", value)
  end
end

local function capture_for_source (name)
  if name == BUILTIN_SOURCE_LOOPBACK then return BUILTIN_CAPTURE_LOOPBACK end
  local stage = name:match ("^(.*)_source$")
  if stage and (ns_modes[name] or stage == "eq" or stage:find ("^echo_cancel")
      or stage:find ("^frame_mic_ec") or stage:find ("^ns") or stage:find ("^dsp")) then
    return stage .. "_capture"
  end
end

local function frame_route_source (name)
  return name and (name == BUILTIN_SOURCE or capture_for_source (name))
end

local function node_generation (names)
  local ids = {}
  for i, name in ipairs (names) do
    local node = audio_nodes:lookup { Constraint { "node.name", "=", name } }
    if not node then return nil, name .. ":missing" end
    if node:get_state () == "error" then return nil, name .. ":error" end
    ids[i] = node.properties ["object.serial"] or node.properties ["object.id"]
  end
  return table.concat (ids, ":")
end

local function recording_routes ()
  local nodes, by_name, by_serial, inputs = {}, {}, {}, {}
  for node in audio_nodes:iterate () do
    local props = node.properties
    local id, name = props ["object.id"], props ["node.name"]
    if id and name then
      local entry = { name = name, group = props ["node.link-group"], id = id,
        serial = props ["object.serial"] or id, autoconnect = props ["node.autoconnect"] ~= "false",
        recorder = props ["media.class"] == "Stream/Input/Audio" and props ["node.virtual"] ~= "true",
        target = props ["target.object"], node = node }
      nodes[id] = entry
      by_name[name] = entry
      by_serial[entry.serial] = entry
    end
  end
  local ec_playback_linked = false
  for link in links_om:iterate () do
    local props = link ["global-properties"]
    local input, output = props ["link.input.node"], props ["link.output.node"]
    if input and output then
      local incoming = inputs[input] or {}
      incoming[#incoming + 1] = { source = nodes[output], active = link.state == "active" }
      inputs[input] = incoming
      -- The reference link is allowed to be paused while the speakers are quiet.
      if nodes[output] and nodes[output].name == OWN_EC_PLAYBACK then
        ec_playback_linked = ec_playback_linked or link.state == "active" or link.state == "paused"
      end
    end
  end

  local monitored, current = {}, {}
  for id, node in pairs (nodes) do
    if node.recorder then
      local incoming = inputs[id]
      local tracks_frame, active = false, false
      for _, link in ipairs (incoming or {}) do
        active = active or link.active
        if link.source and frame_route_source (link.source.name) then
          tracks_frame = true
        end
      end
      local target = by_name[node.target] or by_serial[node.target]
      local reconnecting = not incoming and frame_recorders[node.serial]
      local recording = active or node.node:get_state () == "running" or reconnecting
      if recording and (tracks_frame or (not incoming and (reconnecting or
          frame_route_source (target and target.name or node.target) or (node.autoconnect and not node.target)))) then
        current[node.serial] = true
        monitored[#monitored + 1] = incoming or {}
      end
    end
  end
  frame_recorders = current

  local function connected_recordings (filter_source)
    local through_filter
    local function connected (incoming, filtered, depth)
      local active = false
      for _, link in ipairs (incoming or {}) do
        if link.active then
          if not link.source or not through_filter (link.source, filtered, depth) then return false end
          active = true
        end
      end
      return active
    end
    through_filter = function (source, filtered, depth)
      if source.name == BUILTIN_SOURCE then return filtered end
      if depth == 0 then return false end
      local capture = by_name[capture_for_source (source.name)]
      return capture and capture.group == source.group
          and connected (inputs[capture.id], filtered or source.name == filter_source, depth - 1)
    end
    for _, incoming in ipairs (monitored) do
      if not connected (incoming, filter_source == nil, 8) then return false end
    end
    return true
  end
  return connected_recordings, ec_playback_linked or #monitored == 0, #monitored
end

-- すべてのフィルターを今の状態に合わせる
local apply_all
local function watch_recording_route ()
  if not builtin_source () or state.stream_count == 0 then
    route_timer = false
    return false
  end
  local routes, ec_playback_linked, monitored = recording_routes ()
  if bypass_retry_recorders then
    for serial in pairs (frame_recorders) do
      if not bypass_retry_recorders[serial] then
        bypass_retry_recorders, bypass_ready_checks = nil, 0
        break
      end
    end
  end
  local ec_ok = not selected_ec or (ec_playback_linked and routes (OWN_EC_SOURCE))
  local ns_ok = not selected_ns or routes (selected_ns)
  route_ready = ec_ok and ns_ok and routes ()
  if not route_ready then noise_ready_checks = 0 end
  if route_ready then
    route_failures = 0
    bypass_checks = 0
    -- The route check also succeeds with no matching recorders. Only publish
    -- positive link evidence after inspecting at least one recording path.
    if monitored > 0 and (diagnosed_plan ~= route_plan or diagnosed_noise ~= requested_noise or
        diagnosed_echo ~= requested_echo) then
      local ec_reason = requested_echo and (not ec_pair and "nodes_unavailable" or ec_fallback and "link_failed")
      local ns_reason = requested_noise ~= policy_noise and (not noise_pair and "nodes_unavailable" or "link_failed")
      local degraded = ec_reason or ns_reason or bypass_filters
      local log = degraded and Log.warning or Log.notice
      log (("frame-mic-diag level=%s event=route.verified recorders=%d noise_requested=%d noise_policy=%d" ..
          " custom_noise=%s custom_ec=%s noise_fallback=%s ec_fallback=%s bypass=%s"
          .. " noise_node_issue=%s ec_node_issue=%s"):format (
          degraded and "warning" or "notice", monitored, requested_noise, policy_noise, selected_ns or "none",
          tostring (not not selected_ec), ns_reason or "none", ec_reason or "none", tostring (bypass_filters),
          missing_noise_node or "none", missing_ec_node or "none"))
      diagnosed_plan, diagnosed_noise, diagnosed_echo = route_plan, requested_noise, requested_echo
    end
    -- Wait for a usable raw path, then retry once for these recorders and settings.
    -- Keep a working bypass if re-enabling the filters breaks the path again.
    if bypass_filters and not bypass_retry_recorders and monitored > 0 then
      bypass_ready_checks = bypass_ready_checks + 1
      if bypass_ready_checks == ROUTE_CONFIRM_CHECKS then
        bypass_filters, bypass_retry_recorders, bypass_ready_checks = false, frame_recorders, 0
        ec_fallback, noise_fallback = false, false
        Log.notice ("frame-mic-diag level=notice event=route.retry reason=bypass_reconnected")
        apply_all ()
        return true
      end
    else
      bypass_ready_checks = 0
    end
    -- Keep the recording usable during a relink. Once the fallback route is
    -- stable, retry the requested filter once for this pair and selection.
    if not bypass_filters and noise_fallback and not noise_retry_used and monitored > 0 then
      noise_ready_checks = noise_ready_checks + 1
      if noise_ready_checks == ROUTE_CONFIRM_CHECKS then
        noise_fallback, noise_retry_used, noise_ready_checks = false, true, 0
        Log.notice ("frame-mic-diag level=notice event=route.retry reason=noise_fallback_reconnected")
        apply_all ()
        return true
      end
    else
      noise_ready_checks = 0
    end
    if not tracker_ready then apply_all () end
  elseif bypass_filters then
    bypass_ready_checks = 0
    if bypass_checks < ROUTE_CONFIRM_CHECKS then
      bypass_checks = bypass_checks + 1
      if bypass_checks == ROUTE_CONFIRM_CHECKS then
        Log.warning (("frame-mic-diag level=warning event=route.unverified reason=bypass_did_not_reconnect recorders=%d")
            :format (monitored))
        diagnosed_plan = nil
      end
    end
  else
    route_failures = route_failures + 1
    if route_failures == ROUTE_CONFIRM_CHECKS then
      if not ec_ok or not ns_ok then
        ec_fallback = ec_fallback or not ec_ok
        noise_fallback = noise_fallback or not ns_ok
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

apply_all = function ()
  local metadata = metadata_om:lookup { Constraint { "metadata.name", "=", "filters" } }
  if metadata == nil then
    return
  end
  read_defaults ()
  local recording = builtin_source () and state.stream_count > 0
  local expected = not tracker_ready and {} or nil
  local has_capture_filter = false
  local mode = trial_mode ~= 0 and Settings.get_int (NOISE_KEY) == trial_base and trial_mode or noise_mode ()
  local filter = NS_FILTERS[mode]
  local echo = Settings.get_boolean (ECHO_KEY)
  local ec = state.stream_count > 0 and echo and Settings.get_boolean (GAIN_KEY) == false
  if not recording or mode ~= requested_noise or echo ~= echo_enabled or ec ~= requested_echo then
    bypass_retry_recorders, bypass_ready_checks = nil, 0
  end
  requested_noise, requested_echo, echo_enabled = mode, ec, echo
  local pair = ec
  missing_ec_node, missing_noise_node = nil, nil
  if ec then pair, missing_ec_node = node_generation (OWN_EC_NODES) end
  if pair ~= ec_pair then ec_pair, ec_fallback = pair, false end
  pair = nil
  if recording and filter then pair, missing_noise_node = node_generation ({ filter.source, filter.capture }) end
  if pair ~= noise_pair then
    noise_pair, noise_fallback = pair, false
    noise_retry_used, noise_ready_checks = false, 0
  end
  if not recording then
    bypass_filters, route_ready, frame_recorders = false, false, {}
    diagnosed_plan, bypass_checks = nil, 0
  end
  if recording and filter and (not noise_pair or noise_fallback) then mode = 2 end
  policy_noise = mode
  selected_ec = not bypass_filters and ec_pair and not ec_fallback
  selected_ns = not bypass_filters and NS_FILTERS[mode] and NS_FILTERS[mode].source or nil
  local plan = table.concat ({ tostring(selected_ec and ec_pair or false),
    tostring(selected_ns and noise_pair or false), tostring(mode), tostring(bypass_filters),
    tostring(echo) }, "/")
  if plan ~= route_plan or not recording then
    route_plan, route_failures, route_ready = plan, 0, false
  end
  if recording and not route_timer then
    route_timer = true
    Core.timeout_add (250, watch_recording_route)
  end
  local fallback = has_fallback ()
  local enable = {}
  -- Disable the previous route before enabling the new one.
  for node in filters_om:iterate () do
    local name = node.properties ["node.name"] or ""
    local id = node.properties ["object.id"]
    put_own_filters (metadata, node)
    local enabled = node_enabled (name, mode, fallback)
    if enabled then
      table.insert (enable, id)
    else
      set_disabled (metadata, id, "true")
    end
    if expected then
      expected[id] = enabled and "false" or "true"
      has_capture_filter = has_capture_filter or name == "echo_cancel_source" or name == "dsp_source"
    end
  end
  for _, id in ipairs (enable) do
    set_disabled (metadata, id, "false")
  end
  if has_capture_filter and managers_ready and (not recording or route_ready) then
    -- PipeWire と同期してから、書いた値をノードごとに読み返す。
    Core.sync (function (error)
      if error or tracker_ready or (builtin_source () and state.stream_count > 0 and not route_ready) then return end
      for node_id, disabled in pairs (expected) do
        if metadata:find (node_id, "filter.smart.disabled") ~= disabled then return end
      end
      Core.update_properties { ["frame-mic.tracker-ready"] = "true" }
      tracker_ready = true
      Log.notice ("frame-mic-diag level=notice event=tracker.ready stage=metadata_readback")
    end)
  end
end

local function watch_filter_node (_, node)
  local name = node.properties ["node.name"]
  if not watched_nodes[name] then return end
  node:connect ("state-changed", function (_, old, new)
    if old == "error" or new == "error" then apply_all () end
  end)
  apply_all ()
end
audio_nodes:connect ("object-added", watch_filter_node)
audio_nodes:connect ("object-removed", function (_, node)
  if watched_nodes[node.properties ["node.name"]] then apply_all () end
end)

filters_om:connect ("object-added", function ()
  apply_all ()
end)
-- 自動音量調整なしのエコー除去のプロセスが止まったら、Valve の本体に戻す
filters_om:connect ("object-removed", function ()
  apply_all ()
end)
metadata_om:connect ("object-added", function ()
  apply_all ()
end)

local subscription = Settings.subscribe ("frame-mic.*", function ()
  local requested = Settings.get_int (TRIAL_KEY)
  if requested ~= trial_mode then
    trial_mode, trial_base = requested, Settings.get_int (NOISE_KEY)
    trial_generation = trial_generation + 1
    if requested ~= 0 then
      noise_pair, noise_fallback, bypass_filters = nil, false, false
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
  name = "frame-mic-defaults-changed",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "metadata-changed" },
      Constraint { "metadata.name", "=", "default" },
      Constraint { "event.subject.key", "=", "default.audio.source" },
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
local function read_streams ()
  local count = 0
  for node in streams_om:iterate () do
    if node.properties ["node.virtual"] ~= "true" then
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
