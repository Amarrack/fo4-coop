add_library(wp_core STATIC
  src/bitstream.cpp
  src/messages.cpp
  src/entity_registry.cpp
  src/interpolation.cpp
  src/loopback_transport.cpp
  src/impaired_transport.cpp
  src/multi_transport.cpp
  src/enet_transport.cpp
  src/host_session.cpp
  src/client_session.cpp
  src/diagnostics.cpp
  src/zip_writer.cpp
  src/threat.cpp
  src/anim_filter.cpp
  src/save_book.cpp
  src/drift.cpp
  src/trade.cpp
  src/load_order.cpp
  src/vote.cpp
  src/stewards.cpp)

target_include_directories(wp_core PUBLIC include)
target_include_directories(wp_core PRIVATE ${enet_SOURCE_DIR}/include)
target_link_libraries(wp_core PRIVATE enet)
if(WIN32)
  target_link_libraries(wp_core PRIVATE ws2_32 winmm)
endif()

if(MSVC)
  target_compile_options(wp_core PRIVATE /W4 /permissive-)
  # The Message variant has grown past what one object file holds without it (C1128).
  target_compile_options(wp_core PUBLIC /bigobj)
else()
  target_compile_options(wp_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
