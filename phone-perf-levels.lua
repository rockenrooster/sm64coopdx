-- name: Phone Perf Levels
-- description: Test only (phone-perf.ps1 -Mod phone-perf-levels.lua): every course and castle area for 6 s each (records the shader combiners the base game uses, shader_combiners.bin).

local stops = {
    { LEVEL_CASTLE, 1 }, { LEVEL_CASTLE, 2 }, { LEVEL_CASTLE, 3 }, { LEVEL_CASTLE_COURTYARD, 1 },
    { LEVEL_BOB, 1 }, { LEVEL_WF, 1 }, { LEVEL_JRB, 1 }, { LEVEL_JRB, 2 }, { LEVEL_CCM, 1 }, { LEVEL_CCM, 2 },
    { LEVEL_BBH, 1 }, { LEVEL_HMC, 1 }, { LEVEL_LLL, 1 }, { LEVEL_LLL, 2 }, { LEVEL_SSL, 1 }, { LEVEL_SSL, 2 },
    { LEVEL_SSL, 3 }, { LEVEL_DDD, 1 }, { LEVEL_DDD, 2 }, { LEVEL_SL, 1 }, { LEVEL_SL, 2 }, { LEVEL_WDW, 1 },
    { LEVEL_WDW, 2 }, { LEVEL_TTM, 1 }, { LEVEL_TTM, 2 }, { LEVEL_THI, 1 }, { LEVEL_THI, 2 }, { LEVEL_THI, 3 },
    { LEVEL_TTC, 1 }, { LEVEL_RR, 1 }, { LEVEL_BITDW, 1 }, { LEVEL_BOWSER_1, 1 }, { LEVEL_BITFS, 1 },
    { LEVEL_BOWSER_2, 1 }, { LEVEL_BITS, 1 }, { LEVEL_BOWSER_3, 1 }, { LEVEL_PSS, 1 }, { LEVEL_SA, 1 },
    { LEVEL_WMOTR, 1 }, { LEVEL_TOTWC, 1 }, { LEVEL_COTMC, 1 }, { LEVEL_VCUTM, 1 }, { LEVEL_CASTLE_GROUNDS, 1 },
}
local idx = 0
local t = 0
local PERIOD = 30 * 6

hook_event(HOOK_UPDATE, function()
    t = t + 1
    if t % PERIOD == 0 and idx < #stops then
        idx = idx + 1
        local s = stops[idx]
        warp_to_level(s[1], s[2], 1)
    end
end)
