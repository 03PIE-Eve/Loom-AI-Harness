add_executable(harness_contract_test harness_test.cpp)
target_link_libraries(harness_contract_test PRIVATE loom_ai_harness_service PluginRuntime::Qt)
add_test(NAME harness.contract COMMAND harness_contract_test)

add_executable(harness_workspace_search_test workspace_search_test.cpp)
target_link_libraries(harness_workspace_search_test PRIVATE loom_ai_harness_service PluginRuntime::Qt)
add_test(NAME harness.workspace_search COMMAND harness_workspace_search_test)

add_executable(harness_reminders_test reminders_test.cpp)
target_link_libraries(harness_reminders_test PRIVATE loom_ai_harness_service PluginRuntime::Qt)
add_test(NAME harness.reminders COMMAND harness_reminders_test)

add_executable(harness_calendar_test reminder_calendar_test.cpp)
target_link_libraries(harness_calendar_test PRIVATE loom_ai_harness_service)
add_test(NAME harness.calendar COMMAND harness_calendar_test)

add_executable(harness_workspace_read_test workspace_read_test.cpp)
target_link_libraries(harness_workspace_read_test PRIVATE loom_ai_harness_service PluginRuntime::Qt)
add_test(NAME harness.workspace_read COMMAND harness_workspace_read_test)

add_executable(harness_local_data_test local_data_test.cpp)
target_link_libraries(harness_local_data_test PRIVATE loom_ai_harness_service PluginRuntime::Qt)
add_test(NAME harness.local_data COMMAND harness_local_data_test)

add_executable(harness_platform_test platform_test.cpp)
target_link_libraries(harness_platform_test PRIVATE loom_ai_harness_service PluginRuntime::Qt)
foreach(mode IN ITEMS concurrent interrupted)
    add_test(NAME harness.platform_${mode} COMMAND harness_platform_test ${mode})
    set_tests_properties(harness.platform_${mode} PROPERTIES TIMEOUT 60)
endforeach()
