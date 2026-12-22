-- Run from the repository root: xmake lua apps/desktop/tests/build_define_scope_test.lua windows true
-- Inspect the real Xmake target graph without configuring/downloading packages.
function main(plat, portable)
    import("core.project.config")
    import("core.project.project")
    config.load()
    plat = plat or "windows"
    config.set("plat", plat, {force = true})
    config.set("arch", plat == "macosx" and "arm64" or "x64", {force = true})
    config.set("CROSSDESK_PORTABLE", portable == "true", {force = true})
    config.set("CROSSDESK_VERSION", "v1.5.3-2-20260913", {force = true})
    local targets = project.targets()
    local function flatten(values)
        local result = {}
        local function append(value)
            if type(value) == "table" then
                for _, entry in ipairs(value) do append(entry) end
            elseif value ~= nil then
                table.insert(result, value)
            end
        end
        append(values)
        return result
    end
    local function contains(values, expected)
        return table.contains(flatten(values), expected)
    end
    local function effective_defines(target)
        -- Private dependency defines do not reach this target's compiler.
        return table.join(table.wrap(target:get("defines")),
            flatten(target:get_from("defines", "dep::*", {interface = true})))
    end

    for _, name in ipairs({"minirtc", "media", "common", "crossdesk_wire", "rd_log", "gui"}) do
        for _, define in ipairs(effective_defines(targets[name])) do
            assert(not define:startswith("CROSSDESK_VERSION"), name .. " inherits version macros")
            assert(not define:startswith("CROSSDESK_PORTABLE"), name .. " inherits portable macros")
        end
    end
    assert(contains(effective_defines(targets.gui), "CROSSDESK_HAS_UPDATER=1"),
        "gui must keep stable updater defines across installed and portable builds")
    for _, name in ipairs({"crossdesk", "path_manager"}) do
        assert(contains(effective_defines(targets[name]), "CROSSDESK_PORTABLE=1") ==
            (portable == "true"), name .. " has inconsistent portable layout/configuration")
    end

    local gui = targets.gui
    local version_files = {
        ["apps/desktop/src/gui/application/gui_application.cpp"] = true,
        ["apps/desktop/src/gui/runtime/peer_event_handler.cpp"] = true
    }
    local seen = {}
    for _, file in ipairs(gui:sourcefiles()) do
        local normalized = file:gsub("\\", "/")
        assert(not seen[normalized], "duplicate GUI source: " .. file)
        seen[normalized] = true
        local defines = (gui:fileconfig(file) or {}).defines
        assert(contains(defines, 'CROSSDESK_VERSION="v1.5.3-2-20260913"') ==
            (version_files[normalized] == true), "unexpected version scope: " .. file)
    end
    for file in pairs(version_files) do
        assert(seen[file], "missing version consumer: " .. file)
    end

    assert(targets.crossdesk:basename() == (plat == "windows" and "CrossDeck" or "crossdeck"),
        "unexpected crossdesk output basename: " .. tostring(targets.crossdesk:basename()))
    if portable ~= "true" then
        assert(targets.crossdesk_updater:basename() == "crossdeck_updater",
            "unexpected crossdesk_updater output basename: " .. tostring(targets.crossdesk_updater:basename()))
    end

    if plat == "windows" then
        assert(targets.crossdesk_service:basename() == "crossdeck_service",
            "unexpected crossdesk_service output basename")
        assert(targets.crossdesk_session_helper:basename() == "crossdeck_session_helper",
            "unexpected crossdesk_session_helper output basename")
        assert(targets.crossdesk_privacy_window:basename() == "crossdeck_privacy_window",
            "unexpected crossdesk_privacy_window output basename")
        assert(targets.crossdesk_privacy_cursor_helper:basename() == "crossdeck_privacy_cursor_helper",
            "unexpected crossdesk_privacy_cursor_helper output basename")
        assert(targets.crossdesk_unlock:basename() == "crossdeck_unlock",
            "unexpected crossdesk_unlock output basename")
        if portable ~= "true" then
            assert(targets.crossdesk_install_files:basename() == "crossdeck_install_files",
                "unexpected crossdesk_install_files output basename")
        end
        for _, name in ipairs({"autostart", "windows_autostart_test"}) do
            assert(contains(effective_defines(targets[name]), "CROSSDESK_PORTABLE=1") ==
                (portable == "true"), name .. " has inconsistent autostart privilege policy")
        end
        local resources = {
            crossdesk = portable == "true" and "crossdesk_portable" or "crossdesk",
            crossdesk_service = "crossdesk_service",
            crossdesk_session_helper = "crossdesk_session_helper",
            crossdesk_privacy_window = "crossdesk_privacy_window",
            wgc_plugin = "wgc_plugin"
        }
        for name, resource in pairs(resources) do
            local defines = targets[name]:fileconfig(path.translate(
                "apps/desktop/resources/windows/" .. resource .. ".rc")).defines
            assert(contains(defines, 'CROSSDESK_VERSION_STRING="v1.5.3-2-20260913"'),
                name .. " resource has an incorrect version string")
            assert(contains(defines, "CROSSDESK_VERSION_NUMERIC=1,5,3,0"),
                name .. " resource has an incorrect numeric version")
        end
    end
    print("Build define scopes passed: %s portable=%s", plat, portable)
end
