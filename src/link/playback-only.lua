-- Constrain WirePlumber's privileged auto-links as well as clients' direct
-- links. ``client.id`` is set by PipeWire when it creates each client-node.
local linking = require ("linking-utils")

SimpleEventHook {
  name = "locachy/playback-only",
  after = { "linking/find-best-target", "linking/get-filter-from-target" },
  before = "linking/prepare-link",
  interests = { EventInterest { Constraint { "event.type", "=", "select-target" } } },
  execute = function (event)
    local source, _, item, props, _, target = linking:unwrap_select_target_event (event)
    if not target then return end
    local clients = source:call ("get-object-manager", "client")
    for _, stream in ipairs ({ item, target }) do
      local node = stream:get_associated_proxy ("node")
      local id = node and node.properties ["client.id"]
      local client = id and clients:lookup { Constraint { "bound-id", "=", tonumber (id), type = "gobject" } }
      if client and client.properties ["pipewire.sec.socket"] == "playback/pipewire-0"
          and (stream == target or props ["media.class"] ~= "Stream/Output/Audio"
               or target.properties ["media.class"] ~= "Audio/Sink") then
        event:set_data ("target", nil)
        return
      end
    end
  end,
}:register ()
