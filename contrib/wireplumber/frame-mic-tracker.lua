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
  [3] = { source = "frame_mic_denoise_source", name = "frame-mic-tuner-denoise" },
  [4] = { source = "frame_mic_fft_v2_source", capture = "frame_mic_fft_v2_capture", name = "frame-mic-tuner-fft-v2" },
  [5] = { source = "frame_mic_xiphrnn_source", capture = "frame_mic_xiphrnn_capture", name = "frame-mic-tuner-xiphrnn" },
}
local ns_modes = {}
local own_filters = {}
local watched_ns_nodes = {}
for mode, filter in pairs (NS_FILTERS) do
  ns_modes[filter.source] = mode
  own_filters[filter.name] = true
  if filter.capture then
    watched_ns_nodes[filter.capture] = true
    watched_ns_nodes[filter.source] = true
  end
end

local function noise_mode ()
  local mode = Settings.get_int ("frame-mic.noise-mode")
  if mode > 0 then return mode end
  if Settings.get_boolean ("frame-mic.steady-noise") then return 3 end
  return Settings.get_boolean ("frame-mic.noise-suppression") and 2 or 1
end
-- 自動音量調整なしのエコー除去のノードと、マイク側の smart filter の名前（同じファイル）
local OWN_EC_SOURCE = "frame_mic_ec_source"
local OWN_EC_SINK = "frame_mic_ec_sink"
local OWN_EC_FILTER = "frame-mic-tuner-ec-source"
local ECHO_KEY = "frame-mic.echo-cancel"
local GAIN_KEY = "frame-mic.auto-gain"

local state = {
  stream_count = 0,
  source = "",  -- 既定のマイク（default.audio.source の名前）
}
local tracker_ready = false
local noise_pair = nil
local noise_fallback = false
local noise_timer = false
local noise_failed_checks = 0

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
local function own_ec_wanted ()
  return Settings.get_boolean (GAIN_KEY) == false
      and filters_om:lookup { Constraint { "node.name", "=", OWN_EC_SOURCE } } ~= nil
end

local function valve_ec_use ()
  return builtin_source () and not own_ec_wanted ()
end

local function own_ec_use ()
  return builtin_source () and own_ec_wanted ()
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
    return ECHO_KEY, own_ec_wanted
  end
  if name:find ("^echo_cancel") then
    return ECHO_KEY, function () return not own_ec_wanted () end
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
  if state.stream_count == 0 then return false end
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

local function noise_nodes_ready (filter)
  local capture = audio_nodes:lookup { Constraint { "node.name", "=", filter.capture } }
  local source = filters_om:lookup { Constraint { "node.name", "=", filter.source } }
  if capture and source and capture:get_state () ~= "error" and source:get_state () ~= "error" then
    return capture.properties ["object.id"] .. ":" .. source.properties ["object.id"]
  end
end

local function recordings_use_noise_filter (filter_source)
  local nodes, by_name, inputs = {}, {}, {}
  for node in audio_nodes:iterate () do
    local props = node.properties
    local id, name = props ["object.id"], props ["node.name"]
    if id and name then
      local entry = { name = name, group = props ["node.link-group"], id = id,
        recorder = props ["media.class"] == "Stream/Input/Audio" and props ["node.virtual"] ~= "true",
        target = props ["target.object"], node = node }
      nodes[id] = entry
      by_name[name] = entry
    end
  end
  for link in links_om:iterate () do
    local props = link ["global-properties"]
    local input, output = props ["link.input.node"], props ["link.output.node"]
    if input and output then
      local incoming = inputs[input] or {}
      incoming[#incoming + 1] = { source = nodes[output], active = link.state == "active" }
      inputs[input] = incoming
    end
  end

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

  local connected_frame, waiting_default = false, false
  for id, node in pairs (nodes) do
    if node.recorder then
      local incoming = inputs[id]
      if not incoming then
        if frame_route_source (node.target) or (not node.target and node.node:get_state () == "running") then return false end
        waiting_default = waiting_default or not node.target
      end
      for _, link in ipairs (incoming or {}) do
        if link.source and frame_route_source (link.source.name) then
          if not connected (incoming, false, 8) then return false end
          connected_frame = true
          break
        end
      end
    end
  end
  return connected_frame or not waiting_default
end

-- すべてのフィルターを今の状態に合わせる
local function apply_all ()
  local metadata = metadata_om:lookup { Constraint { "metadata.name", "=", "filters" } }
  if metadata == nil then
    return
  end
  read_defaults ()
  local expected = not tracker_ready and {} or nil
  local has_capture_filter = false
  local mode = noise_mode ()
  local filter = NS_FILTERS[mode]
  local check_noise = filter and filter.capture and state.stream_count > 0 and builtin_source ()
  local pair = check_noise and noise_nodes_ready (filter) or nil
  if pair ~= noise_pair then
    noise_pair, noise_fallback, noise_failed_checks = pair, false, 0
  end
  if check_noise then
    if not pair or noise_fallback then
      mode = 2
    elseif not noise_timer then
      noise_timer = true
      Core.timeout_add (250, function ()
        if noise_pair then
          local active = NS_FILTERS[noise_mode ()]
          noise_failed_checks = active and recordings_use_noise_filter (active.source) and 0 or noise_failed_checks + 1
          if noise_failed_checks < 4 then return true end
          -- Keep the fallback for this recording session. Its own links must not trigger a new switch.
          noise_fallback = true
        end
        noise_timer = false
        apply_all ()
        return false
      end)
    end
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
  if has_capture_filter then
    -- PipeWire と同期してから、書いた値をノードごとに読み返す。
    Core.sync (function (error)
      if error or tracker_ready then return end
      for node_id, disabled in pairs (expected) do
        if metadata:find (node_id, "filter.smart.disabled") ~= disabled then return end
      end
      Core.update_properties { ["frame-mic.tracker-ready"] = "true" }
      tracker_ready = true
    end)
  end
end

local function watch_noise_node (_, node)
  local name = node.properties ["node.name"]
  if not watched_ns_nodes[name] then return end
  node:connect ("state-changed", function (_, old, new)
    if old == "error" or new == "error" then apply_all () end
  end)
  apply_all ()
end
audio_nodes:connect ("object-added", watch_noise_node)
audio_nodes:connect ("object-removed", function (_, node)
  if watched_ns_nodes[node.properties ["node.name"]] then apply_all () end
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

filters_om:activate ()
metadata_om:activate ()
streams_om:activate ()
audio_nodes:activate ()
links_om:activate ()
