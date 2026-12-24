add_executable(wp_tests
  test_main.cpp
  test_bitstream.cpp
  test_messages.cpp
  test_registry.cpp
  test_interpolation.cpp
  test_session.cpp
  test_enet.cpp
  test_diagnostics.cpp
  test_threat.cpp
  test_vote.cpp
  test_anim_filter.cpp
  test_fling.cpp
  test_calendar.cpp
  test_saves.cpp
  test_drift.cpp
  test_rejoin.cpp
  test_scaling.cpp
  test_load_order.cpp
  test_world_rules.cpp
  test_save_name.cpp)
target_link_libraries(wp_tests PRIVATE wp_core doctest::doctest)
add_test(NAME wp_tests COMMAND wp_tests)
