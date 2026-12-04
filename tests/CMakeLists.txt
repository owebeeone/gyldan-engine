gyldan_test_default_check()
set(engine_checks journal history schema pending_trie value_codec merge query replay model_view
    transaction database database_history unit_metadata core_history migration migration_metadata
    migration_read read_index_entry)
if(GYLDAN_ENGINE_READ_INDEX)
    # These require the index to serve reads, so they exist only when it is built in.
    list(APPEND engine_checks read_index read_index_layer)
endif()
foreach(check ${engine_checks})
    add_executable(gyldan_engine_${check}_test ${check}_test.cpp)
    target_link_libraries(gyldan_engine_${check}_test PRIVATE gyldan::engine)
    if(MSVC)
        target_compile_options(gyldan_engine_${check}_test PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /bigobj)
    else()
        target_compile_options(gyldan_engine_${check}_test PRIVATE -Wall -Wextra -Wpedantic
            -Wconversion -Wsign-conversion -Werror)
    endif()
    if(NOT check STREQUAL "read_index")
        # The read index's differential cases are registered one by one below.
        add_test(NAME engine.${check} COMMAND gyldan_engine_${check}_test)
    endif()
endforeach()
find_package(Threads REQUIRED)
target_link_libraries(gyldan_engine_database_test PRIVATE Threads::Threads)
if(GYLDAN_ENGINE_READ_INDEX)
    target_link_libraries(gyldan_engine_read_index_test PRIVATE Threads::Threads)
    target_link_libraries(gyldan_engine_read_index_layer_test PRIVATE Threads::Threads)
endif()
if(GYLDAN_ENGINE_READ_INDEX)
    # The differential cases each compare an indexed and a direct database, and the direct
    # one is slow in a checked debug build. They run as separate tests so that they share
    # the available cores.
    foreach(case ordinary bootstrap children schema retained transactions served owners
            concurrent ordered pressure)
        add_test(NAME engine.read_index.${case} COMMAND gyldan_engine_read_index_test ${case})
    endforeach()
endif()
add_test(NAME engine.commit_preparation COMMAND gyldan_engine_database_test commit-preparation)
add_test(NAME engine.commit_schema COMMAND gyldan_engine_database_test commit-schema)
add_test(NAME engine.property_definition COMMAND gyldan_engine_database_test property-definition)
add_test(NAME engine.multi_parent_birth_cycle COMMAND gyldan_engine_database_test multi-parent-birth-cycle)
add_test(NAME engine.replay_close_links COMMAND gyldan_engine_database_test replay-close-links)
add_test(NAME engine.repeated_close COMMAND gyldan_engine_database_test repeated-close)
add_test(NAME engine.registry_concurrency COMMAND gyldan_engine_database_test registry-concurrency)
if(GYLDAN_ENGINE_READ_INDEX)
    add_executable(gyldan_engine_read_index_benchmark read_index_benchmark.cpp)
    target_link_libraries(gyldan_engine_read_index_benchmark PRIVATE gyldan::engine)
    if(MSVC)
        target_compile_options(gyldan_engine_read_index_benchmark PRIVATE /W4 /WX /permissive-
            /Zc:__cplusplus /bigobj)
    else()
        target_compile_options(gyldan_engine_read_index_benchmark PRIVATE -Wall -Wextra -Wpedantic
            -Wconversion -Wsign-conversion -Werror)
    endif()
    add_test(NAME engine.read_index_benchmark COMMAND gyldan_engine_read_index_benchmark check)
endif()
add_subdirectory(composition)
include("${PROJECT_SOURCE_DIR}/cmake/EngineTesting.cmake")
gyldan_engine_register_package_checks()
