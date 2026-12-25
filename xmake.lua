set_project("libgo")
set_version("3.2.4")

set_config("builddir", "build/xmake")

add_rules("mode.debug", "mode.release")
set_languages("cxx11")

add_cxflags("-fPIC", "-fno-strict-aliasing", "-Wall", "-D__const__=__unused__", "-g")
if is_plat("linux") then
    add_cxflags("-Wno-nonnull-compare")
end
if is_mode("release") then
    add_cxflags("-O3", "-DNDEBUG")
end

option("debugger")
    set_default(false)
    set_description("Enable debugger support")
option_end()

option("hook")
    set_default(true)
    set_description("Enable system call hooks (use --hook=n to disable)")
option_end()

option("small_test")
    set_default(false)
    set_description("Enable small-memory test mode")
option_end()

target("libgo_config")
    set_kind("headeronly")
    set_configvar("ENABLE_DEBUGGER", has_config("debugger") and 1 or 0)
    set_configvar("ENABLE_HOOK", has_config("hook") and 1 or 0)
    set_configdir("$(projectdir)/libgo/common")
    add_configfiles("libgo/common/cmake_config.h.in")

target("libgo_static")
    set_kind("static")
    set_basename("libgo")
    add_includedirs("$(projectdir)")
    add_deps("libgo_config")

    add_files("libgo/common/*.cpp")
    add_files("libgo/context/*.cpp")
    add_files("libgo/task/*.cpp")
    add_files("libgo/scheduler/*.cpp")
    add_files("libgo/routine_sync_libgo/*.cpp")
    add_files("libgo/timer/*.cpp")
    add_files("libgo/cls/*.cpp")
    add_files("libgo/defer/*.cpp")
    add_files("libgo/pool/*.cpp")
    add_files("libgo/debug/*.cpp")

    if has_config("hook") then
        add_files("libgo/netio/unix/*.cpp")
    else
        add_files("libgo/netio/disable_hook/*.cpp")
    end

    on_load(function(target)
        local function asm_suffix()
            local suffix = nil

            if target:is_plat("linux") then
                if target:is_arch("x86_64") then
                    suffix = "x86_64_sysv_elf_gas"
                elseif target:is_arch("i386") then
                    suffix = "i386_sysv_elf_gas"
                elseif target:is_arch("arm64") then
                    suffix = "arm64_aapcs_elf_gas"
                elseif target:is_arch("arm") then
                    suffix = "arm_aapcs_elf_gas"
                end
            elseif target:is_plat("macosx") then
                if target:is_arch("x86_64") then
                    suffix = "x86_64_sysv_macho_gas"
                elseif target:is_arch("i386") then
                    suffix = "i386_sysv_macho_gas"
                elseif target:is_arch("arm64") then
                    suffix = "arm64_aapcs_macho_gas"
                end
            end

            if not suffix then
                raise("unsupported platform/architecture for libgo fcontext asm: %s/%s", tostring(target:plat()), tostring(target:arch()))
            end
            return suffix
        end

        local function write_if_changed(file, content)
            local old = os.isfile(file) and io.readfile(file) or nil
            if old ~= content then
                io.writefile(file, content)
            end
        end

        local suffix = asm_suffix()
        local asmdir = path.join(os.projectdir(), "build", "xmake", "asm")
        os.mkdir(asmdir)

        local specs = {
            {kind = "jump", src = "jump_" .. suffix .. ".S", symbol = "libgo_jump_fcontext"},
            {kind = "make", src = "make_" .. suffix .. ".S", symbol = "libgo_make_fcontext"}
        }

        local generated = {}
        for _, spec in ipairs(specs) do
            local src = path.join(os.projectdir(), "third_party", "boost.context", "libs", "context", "src", "asm", spec.src)
            if not os.isfile(src) then
                raise("fcontext asm source not found: %s", src)
            end

            local content = io.readfile(src)
            content = (content:gsub(spec.kind .. "_fcontext", spec.symbol))
            if not content:find(spec.symbol, 1, true) then
                raise("failed to rename fcontext symbol %s in %s", spec.symbol, src)
            end

            local dst = path.join(asmdir, spec.src)
            write_if_changed(dst, content)
            table.insert(generated, dst)
        end

        target:add("files", generated[1], generated[2])
    end)

if is_plat("linux", "macosx") then
    target("static_hook")
        set_kind("static")
        set_basename("static_hook")
        add_includedirs("$(projectdir)")
        add_deps("libgo_config")
        add_files("libgo/netio/unix/static_hook/static_hook.cpp")
end

target("gtest")
    set_kind("static")
    set_default(false)
    add_includedirs("$(projectdir)/third_party/gtest", "$(projectdir)/third_party/gtest/include")
    add_files("third_party/gtest/src/gtest-all.cc")

target("gtest_main")
    set_kind("static")
    set_default(false)
    add_includedirs("$(projectdir)/third_party/gtest", "$(projectdir)/third_party/gtest/include")
    add_files("third_party/gtest/src/gtest_main.cc")
    add_deps("gtest")

local function add_test_target(source)
    local basename = source:match("([^/\\]+)%.cpp$")
    local name = source:gsub("^.*test/gtest_unit/", "")
    name = name:gsub("[\\/]", "_")
    name = name:gsub("%.cpp$", "")
    name = "test_" .. name

    target(name)
        set_kind("binary")
        set_basename(basename .. ".t")
        set_default(false)
        set_group("tests")
        add_includedirs("$(projectdir)", "$(projectdir)/libgo", "$(projectdir)/third_party/gtest/include", "$(projectdir)/third_party/gtest")
        add_files(source)
        add_deps("libgo_static", "gtest_main", "gtest")

        if has_config("small_test") then
            add_defines("SMALL_TEST")
        end
        -- 部分旧测试包含已弃用的 boost/timer.hpp, 新版Boost默认拒绝编译
        add_defines("BOOST_TIMER_ENABLE_DEPRECATED")

        local boost_includedir = os.getenv("LIBGO_BOOST_INCLUDEDIR")
        if boost_includedir then
            add_includedirs(boost_includedir)
        end
        local boost_linkdir = os.getenv("LIBGO_BOOST_LINKDIR")
        if boost_linkdir then
            add_linkdirs(boost_linkdir)
        end

        if is_plat("linux") then
            add_links("boost_thread", "boost_system", "boost_date_time", "boost_chrono", "boost_regex", "boost_atomic", "pthread", "dl")
        else
            if os.isdir("/opt/homebrew/lib") then
                add_linkdirs("/opt/homebrew/lib")
            end
            if os.isdir("/usr/local/lib") then
                add_linkdirs("/usr/local/lib")
            end
            add_links("boost_thread", "boost_system", "boost_date_time", "boost_chrono", "boost_regex", "boost_atomic", "pthread")
        end
end

for _, source in ipairs(os.files("test/gtest_unit/*.cpp")) do
    add_test_target(source)
end

for _, source in ipairs(os.files("test/gtest_unit/hook/*.cpp")) do
    if not (is_plat("macosx") and source:find("hook/dns%.cpp$")) then
        add_test_target(source)
    end
end
