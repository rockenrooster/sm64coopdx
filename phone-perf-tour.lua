-- name: Phone Perf Tour
-- description: Test only (phone-perf.ps1 -Tour): warps BOB, WF, JRB, LLL, CCM, THI, TTM, castle grounds, 31 s each (the grounds twice as long), then again.

local tour = {
    { LEVEL_BOB, 1, "BOB" }, { LEVEL_WF, 1, "WF" }, { LEVEL_JRB, 1, "JRB" }, { LEVEL_LLL, 1, "LLL" },
    { LEVEL_CCM, 1, "CCM" }, { LEVEL_THI, 1, "THI" }, { LEVEL_TTM, 1, "TTM" }, { LEVEL_CASTLE_GROUNDS, 1, "CG" },
}
local idx = 0
local t = 0
local PERIOD = 30 * 31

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
