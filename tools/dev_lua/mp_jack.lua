-- Live 2-player online Titan jacking test (profiles mp_jack_host + mp_jack_client).
-- Spawns a Spike directly in front of P2 (the client) so the client stuns it (X), jacks it (B),
-- walks forward while riding Spike, attacks (X), and dismounts (B).
@gameplay_ready+4
dev.objective("mp_jack_spike", function(o)
  o:DO_SpawnEnemy("MpJackGroup", "MpJackSpike", "Characters:Spike", "NIS_20", "", 20, false)
end)
@gameplay_ready+6
local streamer = objectManager:lookupObject(":Streamer")
local spike = streamer:GetActorByName("MpJackSpike") or streamer:GetActorByName("ref_MpJackSpike")
-- Host puts Spike right in front of its P2 (the client); Host's snapshot syncs Spike to the client.
local p2 = streamer:GetActorByName("ref_Crash_P2")
if spike ~= nil and p2 ~= nil then
  local v = p2:GetTransformRow(3)
  spike.m_BehaviourController.m_PhysicsBehaviour:Teleport(tovector(v.x, v.y + 0.5, v.z - 2.2))
  devprint("[mp_jack] spike placed at " .. v.x .. " " .. (v.y + 0.5) .. " " .. (v.z - 2.2))
end
@gameplay_ready+14
local streamer = objectManager:lookupObject(":Streamer")
local spike = streamer:GetActorByName("MpJackSpike") or streamer:GetActorByName("ref_MpJackSpike")
local p0 = dev.player(0)
local p1 = dev.player(1)
if p0 ~= nil then local v = p0:GetTransformRow(3) devprint("[mp_jack] t+14 player0 at " .. v.x .. " " .. v.y .. " " .. v.z) end
if p1 ~= nil then local v = p1:GetTransformRow(3) devprint("[mp_jack] t+14 player1 at " .. v.x .. " " .. v.y .. " " .. v.z) end
devprint("[mp_jack] t+14 spike_by_orig_name=" .. tostring(spike ~= nil))
