-- name: Phone Perf Roam
-- description: Test only (phone-perf.ps1 -Roam): the tour's levels, 31 s each, flying laps over each one with a scripted camera (the same path on every run and device).

local tour = {
    { LEVEL_BOB, 1, "BOB" }, { LEVEL_WF, 1, "WF" }, { LEVEL_JRB, 1, "JRB" }, { LEVEL_LLL, 1, "LLL" },
    { LEVEL_CCM, 1, "CCM" }, { LEVEL_THI, 1, "THI" }, { LEVEL_TTM, 1, "TTM" }, { LEVEL_CASTLE_GROUNDS, 1, "CG" },
}
local idx = 0
local t = 0
local PERIOD = 30 * 31

local RADIUS = 3200      -- of the lap around the level's origin
local SPEED = 45         -- units per tick along the lap (a lap takes 15 s)
local CHASE = 70         -- units per tick Mario moves towards the lap at most
local ABOVE = 500        -- flying height over the highest floor
local INWARD = 0x2400    -- the view is turned this far from the lap's direction towards the middle
local NO_FLOOR = -10000

local level = -1         -- the level the path below belongs to
local ang = 0            -- angle on the lap, radians
local baseY = 0          -- no lower than the level's entry point
local stuck = 0

-- the point of the lap at `a`, pulled towards the middle until it is over a floor
local function lap_point(a)
    local r = RADIUS
    while r > 0 do
        local x, z = r * math.sin(a), r * math.cos(a)
        local top = find_floor_height(x, 10000, z)
        if top > NO_FLOOR then return x, z, top end
        r = r - 400
    end
    return nil
end

local function fly(m)
    if m.playerIndex ~= 0 then return end
    local np = gNetworkPlayers[0]
    if np.currLevelNum ~= level then
        level = np.currLevelNum
        ang = math.atan(m.pos.x, m.pos.z)
        baseY = m.pos.y + 300
        stuck = 0
        camera_freeze()
    end
    if m.action ~= ACT_DEBUG_FREE_MOVE then set_mario_action(m, ACT_DEBUG_FREE_MOVE, 0) end
    m.health = 0x880
    m.forwardVel = 0
    m.vel.x, m.vel.y, m.vel.z = 0, 0, 0

    ang = ang + SPEED / RADIUS
    local tx, tz, top = lap_point(ang)
    if tx then
        local dx, dz = tx - m.pos.x, tz - m.pos.z
        local d = math.sqrt(dx * dx + dz * dz)
        local k = (d > CHASE and stuck < 60) and CHASE / d or 1
        local x, z = m.pos.x + dx * k, m.pos.z + dz * k
        local here = find_floor_height(x, 10000, z)
        if here > NO_FLOOR then
            local want = math.max(here + ABOVE, baseY)
            local y = m.pos.y + math.max(-40, math.min(40, want - m.pos.y))
            -- inside the ground (a cliff rose faster than the climb): straight up to the flying height
            if y < here + 100 or find_floor_height(x, y, z) <= NO_FLOOR then y = want end
            m.pos.x, m.pos.y, m.pos.z = x, y, z
            stuck = 0
        else
            stuck = stuck + 1 -- nothing below the way there: wait, and after 2 s jump to the lap
        end
    end
    -- along the lap (sin, cos: the game's forward of an angle), turned towards the middle
    local yaw = (math.floor((ang + math.pi / 2) * 0x8000 / math.pi) + INWARD) % 0x10000
    m.faceAngle.y = yaw < 0x8000 and yaw or yaw - 0x10000
end

local function camera(m)
    if m.playerIndex ~= 0 or level < 0 then return end
    local yaw = m.faceAngle.y
    local fx, fz = sins(yaw), coss(yaw)
    local l = gLakituState
    l.pos.x, l.pos.y, l.pos.z = m.pos.x - fx * 900, m.pos.y + 350, m.pos.z - fz * 900
    l.focus.x, l.focus.y, l.focus.z = m.pos.x + fx * 300, m.pos.y + 60, m.pos.z + fz * 300
    l.curPos.x, l.curPos.y, l.curPos.z = l.pos.x, l.pos.y, l.pos.z
    l.curFocus.x, l.curFocus.y, l.curFocus.z = l.focus.x, l.focus.y, l.focus.z
end

hook_event(HOOK_BEFORE_MARIO_UPDATE, fly)
hook_event(HOOK_MARIO_UPDATE, camera)
hook_event(HOOK_ON_DEATH, function() return false end)

hook_event(HOOK_UPDATE, function()
    t = t + 1
    if t % PERIOD == 0 then
        idx = idx % (#tour + 1) + 1 -- one period more in the last level, then from the top (long runs)
        local e = tour[idx]
        if e then
            print("perftour: " .. e[3])
            warp_to_level(e[1], e[2], 1)
        end
    end
end)
