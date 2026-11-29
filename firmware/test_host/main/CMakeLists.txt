set(SRCS "test_main.c" "test_smoke.c" "test_store.c" "test_link.c" "test_sys.c"
         "test_frame.c" "test_quota.c" "test_log.c" "test_sandbox.c" "test_cfg.c" "test_m3.c" "test_m4.c"
         "test_net_ping.c" "test_tools.c" "test_m5.c" "test_m6.c" "test_mcp.c"
         "test_geo_emit.c" "test_qr.c")

# WHOLE_ARCHIVE is required, not cosmetic: TEST_CASE registers itself from a
# constructor in a translation unit nothing references, so a normal link drops
# the object and the suite silently reports `0 Tests`.
idf_component_register(SRCS ${SRCS}
                       INCLUDE_DIRS "."
                       REQUIRES unity store link sys cfg clock net llm agent tools skills sched geo broker mcp json
                       WHOLE_ARCHIVE)

# IDF includes this file a second time in CMake *script* mode to collect
# requirements, where target commands do not exist. Guard on that mode.
if(NOT CMAKE_SCRIPT_MODE_FILE)
    # The §3 corpus test reads the real doc, so a protocol edit that breaks the
    # codec fails here (`AGENTS.md` non-regression rule 3). Absolute, because the
    # test binary runs from `build/`.
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        PROTOCOL_DOC_PATH="${CMAKE_CURRENT_LIST_DIR}/../../../docs/04-protocol.md")
    # The seed `userfs` image is what a fresh device boots on, so a seed that the
    # schema refuses is a device that never leaves safe mode. Read from the repo
    # for the same reason as the doc above.
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        USERFS_SEED_CONFIG_PATH="${CMAKE_CURRENT_LIST_DIR}/../../userfs/config.json")
    # The two declarative tools the image ships. A query the compiler drops is a tool
    # that reaches its provider with no parameters, which only reading the real file
    # catches.
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        WEATHER_TOOL_PATH="${CMAKE_CURRENT_LIST_DIR}/../../userfs/tools/weather_now.json"
        WEB_SEARCH_TOOL_PATH="${CMAKE_CURRENT_LIST_DIR}/../../userfs/tools/web_search.json")
endif()
