-- name: Phone Perf Menu
-- description: Test only (phone-perf.ps1 -Mod phone-perf-menu.lua): Bob-omb Battlefield, the pause menu opened 40 s in and left open (the frame that opens it, then what an open menu costs per frame).

local t = 0
local OPEN_AT = 30 * 40

hook_event(HOOK_UPDATE, function()
    t = t + 1
    if t == 30 * 10 then
        print("perfmenu: BOB")
        warp_to_level(LEVEL_BOB, 1, 1)
    elseif t == OPEN_AT then
        print("perfmenu: pause menu")
        djui_open_pause_menu()
    end
end)
