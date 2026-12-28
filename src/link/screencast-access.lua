-- Screen remotes get one immutable snapshot, never a permission manager
-- that could undo OpenPipeWireRemote's narrowing after fd handoff.
local capture = "org.locachy.screencast"
local producer = capture .. "-provider"
local linking = require ("linking-utils")
local objects = ObjectManager { Interest { type = "GlobalProxy" } }
objects:activate ()

local function owner_of (clients, node)
  local id = node and tonumber (node.properties["client.id"])
  return id and clients:lookup { Constraint { "bound-id", "=", id, type = "gobject" } }, id
end

local function same_instance (a, b)
  return a["pipewire.sec.instance-id"] and a["pipewire.sec.instance-id"] == b["pipewire.sec.instance-id"]
      and a["pipewire.sec.app-id"] == b["pipewire.sec.app-id"]
end

SimpleEventHook {
  name = "locachy/screencast-access",
  before = "client/find-config-access",
  interests = { EventInterest { Constraint { "event.type", "=", "select-access" } } },
  execute = function (event)
    local client = event:get_subject ()
    local props = client.properties
    local engine = props["pipewire.sec.engine"]
    if engine ~= capture and engine ~= producer then return end
    local grant = { ["any"] = "-", [0] = "rx" }
    local nodes = {}
    local source = event:get_source ()
    local clients = source:call ("get-object-manager", "client")
    if engine == capture and not props["pipewire.sec.instance-id"] then
      event:stop_processing ()
      return
    end
    if engine == capture then
      for node in source:call ("get-object-manager", "node"):iterate {
        Constraint { "media.class", "=", "Video/Source", type = "pw-global" }
      } do
        local owner, id = owner_of (clients, node)
        if owner and owner.properties["pipewire.sec.engine"] == producer and same_instance (props, owner.properties) then
          grant[node["bound-id"]] = "rx"
          nodes[node["bound-id"]] = true
          grant[id] = "r"
        end
      end
    end
    for object in objects:iterate () do
      local p = object["global-properties"]
      if p and (p["factory.name"] == "client-node" or nodes[tonumber (p["node.id"])]) then
        grant[object["bound-id"]] = "rx"
      end
    end
    client:update_permissions (grant)
    event:stop_processing ()
  end,
}:register ()

-- PipeWire checks both node owners, not only the privileged link creator.
-- Let the producer see the exact matching reader node, never other nodes or
-- a universal link permission. The reader's one-time grants are untouched.
AsyncEventHook {
  name = "locachy/prepare-screencast-link",
  after = "linking/prepare-link", before = "linking/link-target",
  interests = { EventInterest { Constraint { "event.type", "=", "select-target" } } },
  steps = { start = { next = "none", execute = function (event, transition)
    local source, _, item, props, _, target = linking:unwrap_select_target_event (event)
    if not target then transition:advance (); return end
    local clients = source:call ("get-object-manager", "client")
    local stream = item:get_associated_proxy ("node")
    local reader = owner_of (clients, stream)
    local writer = owner_of (clients, target:get_associated_proxy ("node"))
    if reader and writer and props["item.node.direction"] == "input" and
        reader.properties["pipewire.sec.engine"] == capture and
        writer.properties["pipewire.sec.engine"] == producer and
        same_instance (reader.properties, writer.properties) then
      local grant = { [stream["bound-id"]] = "r" }
      for port in stream:iterate_ports () do grant[port["bound-id"]] = "r" end
      writer:update_permissions (grant)
      Core.sync (function (err)
        if err then transition:return_error (err) else transition:advance () end
      end)
    else
      transition:advance ()
    end
  end } },
}:register ()

-- Restrict Client (self only) and Link (audio endpoints only) by real global
-- type on the config permission managers. Video links and other clients stay
-- invisible while PulseAudio streams still see their own sink links.
local extended = {}
local nodes_om = ObjectManager { Interest { type = "node" } }
nodes_om:activate ()

local function audio_class (m, playback_only)
  if not m then return false end
  if playback_only then return m == "Audio/Sink" or m == "Stream/Output/Audio" end
  return m:match ("^Audio/") ~= nil or m:match ("^Stream/[^/]+/Audio$") ~= nil
end

SimpleEventHook {
  name = "locachy/narrow-audio-pm",
  after = "client/find-config-access", before = "client/apply-access",
  interests = { EventInterest { Constraint { "event.type", "=", "select-access" } } },
  execute = function (event)
    local pm = event:get_data ("permission-manager")
    if not pm or extended[pm] then return end
    local sock = event:get_subject ().properties["pipewire.sec.socket"]
    if sock ~= "restricted/pipewire-0" and sock ~= "isolated/pipewire-0" and sock ~= "playback/pipewire-0" then return end
    extended[pm] = true
    pm:add_interest_match (function (_, c, obj)
      return obj["bound-id"] == c["bound-id"] and Perm.RX or Perm.NONE
    end, Interest { type = "client" })
    pm:add_interest_match (function (_, c, obj)
      local p = obj["global-properties"]
      local out = p and tonumber (p["link.output.node"])
      local inp = p and tonumber (p["link.input.node"])
      local n1 = out and nodes_om:lookup { Constraint { "bound-id", "=", out, type = "gobject" } }
      local n2 = inp and nodes_om:lookup { Constraint { "bound-id", "=", inp, type = "gobject" } }
      local pb = c.properties["pipewire.sec.socket"] == "playback/pipewire-0"
      return n1 and n2 and audio_class (n1.properties["media.class"], pb)
          and audio_class (n2.properties["media.class"], pb) and Perm.RX or Perm.NONE
    end, Interest { type = "link" })
  end,
}:register ()
