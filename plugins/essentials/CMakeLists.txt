# readyup-essentials -> build/plugins/essentials.so: server basics apart from the match flow
# (admins, map change / reload / restart, default maps per mode: readyup.essentials.v1). Shares the map entry parsing with the match plugin.
readyup_add_plugin(essentials essentials_plugin.cpp essentials_rules.cpp client_frames.cpp
  ${CMAKE_SOURCE_DIR}/plugins/match/readyup/map_names.cpp ${CMAKE_SOURCE_DIR}/libs/readyup/status_snapshot.cpp)
target_link_libraries(readyup_plugin_essentials PRIVATE pthread)  # client_frames' search thread
target_include_directories(readyup_plugin_essentials PRIVATE ${CMAKE_SOURCE_DIR}/plugins/match ${CMAKE_SOURCE_DIR}/libs)
target_compile_definitions(readyup_plugin_essentials PRIVATE ESSENTIALS_VERSION="${READYUP_SEMVER}")
readyup_embed_locales(readyup_plugin_essentials ${CMAKE_CURRENT_SOURCE_DIR}/locales)

# admins.json, name matching, when map commands are refused, default maps per mode
# (essentials_rules.h; ctest `essentials_rules`).
add_executable(essentials_rules_test tests/essentials_rules_test.cpp essentials_rules.cpp
  ${CMAKE_SOURCE_DIR}/plugins/match/readyup/map_names.cpp ${CMAKE_SOURCE_DIR}/libs/readyup/status_snapshot.cpp)
target_include_directories(essentials_rules_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/libs
  ${CMAKE_SOURCE_DIR}/plugins/match)
target_compile_options(essentials_rules_test PRIVATE -Wall -Wextra)
readyup_embed_locales(essentials_rules_test ${CMAKE_CURRENT_SOURCE_DIR}/locales)
add_test(NAME essentials_rules COMMAND essentials_rules_test)

# sv_maxclientframes: the cvar data layout check and the client_frames setting (client_frames.h;
# ctest `essentials_client_frames`).
add_executable(essentials_client_frames_test tests/client_frames_test.cpp client_frames.cpp)
target_include_directories(essentials_client_frames_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/core/include)
target_compile_options(essentials_client_frames_test PRIVATE -Wall -Wextra)
target_link_libraries(essentials_client_frames_test PRIVATE pthread)
add_test(NAME essentials_client_frames COMMAND essentials_client_frames_test)
