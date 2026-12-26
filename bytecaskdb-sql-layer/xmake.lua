-- bytecaskdb-sql-layer: SQL on the engine's public API (#487). MIT, like the
-- core. Nothing here includes a MariaDB header or depends on the plugin.
-- prototype: the end-to-end prototype of #497.

-- Third-party dependencies, fetched by git at a pinned tag or commit and
-- built from source (neither is a known-good xmake-repo package). The root
-- xmake.lua includes this file only with `xmake f --sql_layer=y`, which is
-- what keeps them from being fetched otherwise; both are required, so a
-- failed fetch or build fails configure at the package, not a later compile.

-- libpg_query: PostgreSQL 17's parser as a library, with its protobuf-c
-- output and the bundled protobuf-c runtime (no system protobuf). Its own
-- code is BSD-3-Clause; the PostgreSQL sources are under the PostgreSQL
-- licence.
package("libpg_query")
    set_homepage("https://github.com/pganalyze/libpg_query")
    set_urls("https://github.com/pganalyze/libpg_query.git")
    add_versions("6.2.5", "17-6.2.5")
    -- The PostgreSQL headers its own files are built with, for pg_tsearch
    -- (below), which runs on its runtime. A config, so that an install made
    -- before they were added is not reused.
    add_configs("server_headers", {description = "Install PostgreSQL's server headers.", default = true, type = "boolean", readonly = true})
    on_install("linux", "macosx", function (package)
        -- pg_query_parse_plpgsql leaks its parse's stderr buffer (one byte)
        -- when a body does not parse or the input holds no function: freed
        -- here, as its success path frees it, so LeakSanitizer stays clean.
        local plpgsql = "src/pg_query_parse_plpgsql.c"
        local fixes = {
            {"\t\tif (result.error != NULL) {\n\t\t\tpg_query_exit_memory_context(ctx);",
             "\t\tif (result.error != NULL) {\n\t\t\tfree(parse_result.stderr_buffer);\n\t\t\tpg_query_exit_memory_context(ctx);"},
            {"\t\tresult.plpgsql_funcs = strdup(\"[]\");\n\t\tpg_query_exit_memory_context(ctx);",
             "\t\tresult.plpgsql_funcs = strdup(\"[]\");\n\t\tfree(parse_result.stderr_buffer);\n\t\tpg_query_exit_memory_context(ctx);"},
        }
        for _, fix in ipairs(fixes) do
            local _, n = io.replace(plpgsql, fix[1], fix[2], {plain = true})
            assert(n == 1, "libpg_query: the stderr-buffer fix no longer applies to " .. plpgsql)
        end
        local cc = package:build_getenv("cc") or "cc"
        os.vrunv("make", {"build", "-j4", "CC=" .. cc})
        os.cp("libpg_query.a", package:installdir("lib") .. "/")
        os.cp("pg_query.h", package:installdir("include") .. "/")
        os.cp("postgres_deparse.h", package:installdir("include") .. "/")
        os.cp("protobuf/pg_query.pb-c.h", package:installdir("include", "protobuf") .. "/")
        os.cp("vendor/protobuf-c/protobuf-c.h", package:installdir("include", "protobuf-c") .. "/")
        os.cp("src/postgres/include/*", package:installdir("server") .. "/")
    end)
    on_test(function (package)
        assert(package:has_cfuncs("pg_query_parse_protobuf", {includes = "pg_query.h"}))
    end)
package_end()
add_requires("libpg_query 6.2.5")

-- PostgreSQL's text search sources (docs/text_search_design.md, *The
-- analyzer*): the files pg_tsearch compiles, unmodified but for the four
-- places below, and the headers they need. The version is the proof
-- machine's, to the minor (.github/workflows/sql-layer.yml): raise the two
-- together, with the analyzer version. Under the PostgreSQL licence, but for
-- the stemmer, BSD-3-Clause.
package("postgresql_tsearch")
    set_homepage("https://www.postgresql.org")
    set_urls("https://ftp.postgresql.org/pub/source/v$(version)/postgresql-$(version).tar.bz2")
    add_versions("17.12", "9cf136a703d8ee2f83465c43be4e9e8e7930c82b0bfba13be7e2537be769ac55")
    set_policy("package.install_always", false)
    add_configs("revision", {description = "Counts the changes to what on_install takes, so that an earlier copy is not used.", default = 1, type = "number"})
    on_install(function (package)
        local sources = {
            "backend/tsearch/wparser.c", "backend/tsearch/wparser_def.c", "backend/tsearch/ts_parse.c",
            "backend/tsearch/to_tsany.c", "backend/tsearch/ts_locale.c", "backend/utils/adt/tsvector.c",
            "backend/utils/adt/tsvector_parser.c", "backend/utils/adt/tsvector_op.c", "backend/utils/adt/tsquery.c",
            "backend/utils/adt/tsquery_util.c", "backend/utils/adt/tsquery_cleanup.c", "backend/utils/adt/tsquery_op.c",
            "backend/utils/adt/tsrank.c", "backend/utils/hash/pg_crc.c", "port/qsort_arg.c",
            "common/unicode_category.c", "common/unicode_case.c", "backend/snowball/libstemmer/api.c",
            "backend/snowball/libstemmer/utilities.c", "backend/snowball/libstemmer/stem_UTF_8_*.c",
        }
        for _, source in ipairs(sources) do
            os.cp(path.join("src", source), package:installdir("src") .. "/")
        end
        -- The four places changed. Each is PostgreSQL's in one place alone.
        local changed = function (file, from, to)
            local _, places = io.replace(path.join(package:installdir("src"), file), from, to, {plain = true})
            assert(places == 1, "postgresql_tsearch: " .. file .. " no longer has the line \"" .. from:trim() .. "\" once")
        end
        -- tsrank.c returns the weights it is given from a static array, which
        -- two threads would share.
        -- TLS: scratch  four numbers, read before the call that wrote them ends.
        changed("tsrank.c", "static float ws[", "static _Thread_local float ws[")
        -- Two loops whose time is quadratic in what they are given, and which
        -- PostgreSQL never leaves early: of ts_rank, over each two words of
        -- the query, and of ts_headline, over the fragments asked for.
        changed("tsrank.c", "\t\t\tfor (k = 0; k < i; k++)\n\t\t\t{\n",
                "\t\t\tfor (k = 0; k < i; k++)\n\t\t\t{\n\t\t\t\tCHECK_FOR_INTERRUPTS();\n")
        changed("wparser_def.c", "\tfor (f = 0; f < max_fragments; f++)\n\t{\n",
                "\tfor (f = 0; f < max_fragments; f++)\n\t{\n\t\tCHECK_FOR_INTERRUPTS();\n")
        -- A query's strings, laid out again without its stop words, are past
        -- what an operand's 20 bits place where they are over 1 MB, which
        -- PostgreSQL's other makers of a query refuse in these words.
        changed("tsquery_cleanup.c", "\t\top->distance = operands - GETOPERAND(out);\n",
                "\t\tif (operands - GETOPERAND(out) > MAXSTRPOS)\n\t\t\tereport(ERROR,\n" ..
                "\t\t\t\t\t(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),\n\t\t\t\t\t errmsg(\"tsquery is too large\")));\n" ..
                "\t\top->distance = operands - GETOPERAND(out);\n")
        -- The parser of ts_headline's options, alone of the commands on text
        -- search objects.
        local commands = io.readfile("src/backend/commands/tsearchcmds.c")
        local function_named = function (name)
            local at = commands:find("\n" .. name .. "(", 1, true)
            local first = at and commands:sub(1, at - 1):match("^.*\n()")
            local last = at and commands:find("\n}\n", at, true)
            assert(first and last, "postgresql_tsearch: no function " .. name .. " in tsearchcmds.c")
            return commands:sub(first, last + 2)
        end
        io.writefile(path.join(package:installdir("src"), "deflist.c"), table.concat({
            '#include "postgres.h"\n#include "commands/defrem.h"\n#include "common/string.h"\n#include "nodes/makefuncs.h"\n',
            '#include "utils/builtins.h"\n#include "varatt.h"\n', function_named("buildDefItem"),
            function_named("deserialize_deflist")}, "\n"))
        -- Headers in two directories, since libpg_query's stand between
        -- them: `first` holds what its copies, of another minor, must not
        -- hide; `rest` is read for what it does not have.
        local first = package:installdir("first")
        os.cp("src/include/tsearch", first .. "/")
        os.cp("src/include/snowball", first .. "/")
        os.cp("src/include/mb/pg_wchar.h", path.join(first, "mb") .. "/")
        os.cp("src/include/common/unicode_*.h", path.join(first, "common") .. "/")
        os.cp("src/include/*", package:installdir("rest") .. "/")
        -- The stop words as C strings, in byte order, which pg_tsearch.c
        -- searches: a list for each language that has a stemmer, empty for
        -- those without a file.
        local lists = {}
        for _, stemmer in ipairs(os.files("src/backend/snowball/libstemmer/stem_UTF_8_*.c")) do
            local language = path.basename(stemmer):match("^stem_UTF_8_(%l+)$")
            local file = "src/backend/snowball/stopwords/" .. language .. ".stop"
            local words = {}
            for word in (os.isfile(file) and io.readfile(file) or ""):gmatch("%S+") do
                assert(not word:find('["\\]'), file .. ": a word that is no C string: " .. word)
                table.insert(words, word)
            end
            table.sort(words, function (a, b)
                for i = 1, math.min(#a, #b) do
                    if a:byte(i) ~= b:byte(i) then return a:byte(i) < b:byte(i) end
                end
                return #a < #b
            end)
            for i, word in ipairs(words) do words[i] = '"' .. word .. '", ' end
            table.insert(lists, "static const char* const stop_words_" .. language .. "[] = {" .. table.concat(words) .. "NULL};\n")
        end
        io.writefile(path.join(first, "stop_words.inc"), table.concat(lists))
    end)
package_end()
add_requires("postgresql_tsearch 17.12", {configs = {revision = 4}})

-- TinyCC: compiles plans in process (the run-time tier, #493). LGPL-2.1;
-- linked statically here, which is acceptable for a prototype that does not
-- ship. Pinned to a mob-branch commit: the last release, 0.9.27, is from 2017.
--
-- It maps a plan's code writable, then mprotects it executable, which SELinux
-- in enforcing mode refuses ("mprotect failed"). Built with --with-selinux it
-- maps the code through a file instead, which works in every mode. That is
-- chosen here whenever SELinux is enabled on the build machine, as a package
-- config so that xmake rebuilds the package when that changes.
local function selinux_enabled()
    return os.exists("/sys/fs/selinux/enforce")
end

package("tinycc")
    set_homepage("https://bellard.org/tcc/")
    set_urls("https://github.com/TinyCC/tinycc.git")
    add_versions("2026.09.26", "9db1105c32afd3dcf0c28b8186f08e63c761b2b5")
    add_links("tcc")
    add_syslinks("dl", "pthread")
    add_configs("selinux", {description = "Map plan code through a file, for SELinux enforcing.", default = false, type = "boolean"})
    on_install("linux", function (package)
        local cc = package:build_getenv("cc") or "cc"
        local args = {"--prefix=" .. package:installdir(), "--cc=" .. cc}
        if package:config("selinux") then table.insert(args, "--with-selinux") end
        os.vrunv("./configure", args)
        os.vrunv("make", {"-j4"})
        os.vrunv("make", {"install"})
    end)
    on_test(function (package)
        assert(package:has_cfuncs("tcc_new", {includes = "libtcc.h"}))
    end)
package_end()
add_requires("tinycc 2026.09.26", {configs = {selinux = selinux_enabled()}})

-- libuv: non-blocking event loop for sql_layer_server (docs/session_design.md).
-- MIT-licensed C; linked only into the server binary.
add_requires("libuv")

-- PostgreSQL's text search as a C library (tsearch/pg_tsearch.h): its files
-- from the package above, and the layer's own, over libpg_query's runtime.
-- PostgreSQL's code relies on signed overflow wrapping and on aliasing. A
-- sanitizer instruments it as it does the layer, so that the fuzzer sees its
-- branches; but for MSan, to which every store of libpg_query's, a prebuilt
-- package, is an uninitialized read.
target("pg_tsearch")
    set_kind("static")
    set_default(false)
    set_languages("gnu17")
    add_files("tsearch/*.c", {force = {cflags = {"-Wno-everything", "-Wall", "-Wextra"}}})
    add_packages("libpg_query", "postgresql_tsearch", {links = {}})
    add_cflags("-fwrapv", "-fno-strict-aliasing", "-fPIC", {force = true})
    on_config(function (t)
        local sanitizer = get_config("sanitizer") or ""
        if sanitizer ~= "" and not sanitizer:find("memory", 1, true) then
            t:add("cflags", "-fsanitize=" .. sanitizer, "-fno-sanitize-recover=undefined", {force = true})
        end
        local sources = t:pkg("postgresql_tsearch")
        local runtime = t:pkg("libpg_query")
        if not sources or not runtime then return end  -- not installed yet
        local pg = sources:installdir()
        t:add("files", path.join(pg, "src", "*.c"), {force = {cflags = {"-w", "-include", "pg_tsearch_port.h"}}})
        t:add("includedirs", path.join(os.scriptdir(), "tsearch"))
        t:add("sysincludedirs", path.join(pg, "first"), path.join(pg, "first", "snowball"),
              path.join(pg, "first", "snowball", "libstemmer"), path.join(runtime:installdir(), "server"),
              path.join(pg, "rest"))
    end)

-- C++23 modules, as the engine (the root sets the modules policy for every
-- target): one interface unit per module (bytecask.sql.<name>), holding its
-- declarations and definitions, public so sql_layer_tests imports them. The
-- one header is algebra/bc_plan.h, the C contract; algebra/plan_api.cpp, its
-- extern "C" definitions and the struct bc_ctx behind them, is a plain
-- translation unit.
--
-- Built twice, as the engine is (bytecask, bytecask_testing): sql_layer, and
-- sql_layer_testing with BYTECASK_SQL_TESTING, which adds the test-only calls
-- of the embedded API (Database::table_rows). The tests and the bytecask_sql
-- module link the testing build; nothing else does.
local function sql_layer_library(name, testing)
    target(name)
        set_kind("static")
        set_default(false)
        add_deps("bytecask")
        add_deps("pg_tsearch", {public = true})
        add_linkorders(name, "pg_tsearch", "pg_query", {public = true})  -- each calls the next
        add_rules("bytecask.native_flags")
        add_includedirs("..", {public = true})
        add_files("codec/*.cppm", "catalog/*.cppm", "algebra/*.cppm", "sql/*.cppm", "plan/*.cppm", "api/*.cppm",
                  {public = true})
        add_files("algebra/plan_api.cpp")
        add_packages("libpg_query", "tinycc", {public = true})
        if testing then
            -- Public: a dependent target may build the module files with its own flags.
            add_defines("BYTECASK_SQL_TESTING", {public = true})
            -- Linked into the bytecask_sql Python module, a shared object, as the
            -- engine's library is into bytecaskdb_python. The production build
            -- links into no shared object.
            add_cxxflags("-fPIC", {force = true})
        end
        if (get_config("sanitizer") or ""):find("memory", 1, true) then
            -- No std-module probe under -nostdinc++; see bytecask.catch2 in the
            -- root xmake.lua, which does the same for the test target.
            set_policy("build.c++.modules.std", false)
        end
        -- Public: tcc_loader.cppm, a public interface unit, uses both, and a
        -- dependent target may build its module file with its own flags.
        add_defines("SQL_LAYER_ALGEBRA_DIR=\"" .. path.join(os.scriptdir(), "algebra") .. "\"", {public = true})
        on_config(function (t)
            local tcc = t:pkg("tinycc")
            if tcc then
                t:add("defines", "SQL_LAYER_TCC_LIB_PATH=\"" .. path.join(tcc:installdir(), "lib", "tcc") .. "\"",
                      {public = true})
            end
        end)
    target_end()
end

sql_layer_library("sql_layer", false)
sql_layer_library("sql_layer_testing", true)

target("sql_layer_tests")
    set_kind("binary")
    set_default(false)
    add_deps("sql_layer_testing")
    add_rules("bytecask.native_flags")
    add_rules("bytecask.catch2")
    set_languages("c17", "c++23")
    -- The tests, and the fixtures they share as modules (bytecask.sql.tests.*).
    add_files("tests/*.cpp", "tests/*.cppm")
    -- The TPROC-C harness's module, for its smoke test.
    add_files("harness/tprocc.cppm", "server/pg_text.cppm", "server/pg_wire.cppm", "server/pg_session.cppm", "server/vacuum_thread.cppm")
    -- The engine's counted allocation-failure seam (tests/alloc_faults.h):
    -- it replaces the global operator new in this binary.
    add_files("../tests/alloc_faults.cpp", {defines = "BYTECASK_TESTING"})
    add_includedirs("../bytecaskdb")
    -- The hand-written plans, compiled by clang as C. Every plan defines
    -- plan(); each is renamed so several link into one binary.
    add_includedirs("algebra")
    add_defines("SQL_LAYER_PLANS_DIR=\"" .. path.join(os.scriptdir(), "plans") .. "\"")
    -- The TPROC-C procedures the HammerDB gate loads (hammerdb/tprocc_procs.sql).
    add_defines("SQL_LAYER_HAMMERDB_DIR=\"" .. path.join(os.scriptdir(), "hammerdb") .. "\"")
    add_defines("SQL_LAYER_GOLDEN_DIR=\"" .. path.join(os.scriptdir(), "tests", "golden") .. "\"")
    for _, name in ipairs({"insert", "select_by_id", "select_name_range", "update_qty", "delete_by_id"}) do
        add_files("plans/" .. name .. ".c", {defines = "plan=plan_" .. name,
                  cflags = "-Wno-declaration-after-statement"})
    end

-- Micro-benchmarks of the plan API's fixed costs (bench/sql_layer_bench.cpp).
-- Not built by default and not run in CI. Build in releasedbg, as the
-- published numbers were: release's LTO link fails where llvm-ar is older
-- than clang.
target("sql_layer_bench")
    set_kind("binary")
    set_default(false)
    add_deps("sql_layer")
    add_rules("bytecask.native_flags")
    add_files("bench/*.cpp")

-- libFuzzer targets of jsonb's decoder and parser (docs/jsonb_design.md,
-- *Tests of jsonb by stage*) and of text search (docs/text_search_design.md,
-- *Tests*): their properties also run, over generated mutations, in
-- sql_layer_tests. Not built by default and not run in CI.
-- Build: CLANG_TARGET_TRIPLE=$(clang --print-target-triple) xmake f --sanitizer=fuzzer,address -m debug --sql_layer=y -y
--        xmake build fuzz_sql_jsonb_decode   (or fuzz_sql_jsonb_parse, fuzz_sql_tsearch)
for _, name in ipairs({"jsonb_decode", "jsonb_parse", "tsearch"}) do
    target("fuzz_sql_" .. name)
        set_kind("binary")
        set_default(false)
        add_deps("sql_layer")
        add_rules("bytecask.native_flags")
        add_files("tests/fuzz/fuzz_" .. name .. ".cpp")
    target_end()
end

-- The TPROC-C harness (docs/testing_design.md, *The TPROC-C harness*):
-- TPROC-C through the embedded API, and Elle histories through SQL. Not
-- built by default and not run in CI; its smoke test is in sql_layer_tests.
-- Linked against the testing build for the engine's stats().
-- Build: xmake f -m releasedbg --sql_layer=y && xmake build sql_layer_tprocc
target("sql_layer_tprocc")
    set_kind("binary")
    set_default(false)
    add_deps("sql_layer_testing")
    add_rules("bytecask.native_flags")
    -- pg_text: load --sql-out writes values in PostgreSQL's text format.
    add_files("harness/*.cpp", "harness/*.cppm", "tests/tprocc_schema.cppm", "server/pg_text.cppm")

-- The PostgreSQL wire-protocol server (docs/server_design.md): the layer for
-- HammerDB and any libpq client. Not built by default. Linked against the
-- production build. The wire tests (tests/server/) and the proof tests'
-- wire target start it.
-- Build: xmake f --sql_layer=y && xmake build sql_layer_server
target("sql_layer_server")
    set_kind("binary")
    set_default(false)
    add_deps("sql_layer")
    add_rules("bytecask.native_flags")
    add_files("server/*.cpp", "server/*.cppm")
    add_packages("libuv")

-- The Python module the proof tests drive (tests/proof/, #515): open,
-- execute, close, the catalog, and a table's rows. Not built by default.
-- Build: xmake f --sql_layer=y && xmake build bytecask_sql
-- Usage: PYTHONPATH=bytecaskdb-sql-layer/python python3 -m pytest bytecaskdb-sql-layer/tests/proof
target("bytecask_sql")
    set_kind("shared")
    set_default(false)
    add_deps("sql_layer_testing")
    add_rules("bytecask.native_flags")
    add_rules("bytecask.nanobind")
    set_values("nanobind.module", "bytecask_sql")
    set_values("nanobind.targetdir", "bytecaskdb-sql-layer/python")
    add_files("python/bytecask_sql_module.cpp")
