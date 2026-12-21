-- Live 2-player online reverse Titan jacking test (profiles mp_jack_rev_host + mp_jack_rev_client).
-- Spawns a Spike directly in front of P1 (the host) so the HOST stuns it (X), jacks it (B),
-- walks forward while riding Spike, attacks (X), and dismounts (B), while the CLIENT sees everything synced.
@gameplay_ready+4
dev.objective("mp_jack_rev_spike", function(o)
  o:DO_SpawnEnemy("MpJackRevGroup", "MpJackRevSpike", "Characters:Spike", "NIS_20", "", 20, false)
end)
@gameplay_ready+6
local streamer = objectManager:lookupObject(":Streamer")
local spike = streamer:GetActorByName("MpJackRevSpike") or streamer:GetActorByName("ref_MpJackRevSpike")
local p0 = dev.player(0)
if spike ~= nil and p0 ~= nil then
  local v = p0:GetTransformRow(3)
  spike.m_BehaviourController.m_PhysicsBehaviour:Teleport(tovector(v.x, v.y + 0.5, v.z - 2.2))
  devprint("[mp_jack_rev] spike placed at " .. v.x .. " " .. (v.y + 0.5) .. " " .. (v.z - 2.2))
end
