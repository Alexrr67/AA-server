cmake_minimum_required(VERSION 3.20)
project(http_server LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Требуемая команда сборки не задаёт CMAKE_BUILD_TYPE. Для неё выбираем
# Release; санитайзерные конфигурации обычно задают только CXX_FLAGS.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
               Debug Release RelWithDebInfo MinSizeRel)
endif()

find_package(Threads REQUIRED)
find_package(nlohmann_json 3.11 REQUIRED)

add_library(http_core STATIC
  config/config.cpp
  handlers/handler.cpp
  http/http_request.cpp
  http/http_response.cpp
  server/pipeline.cpp
  server/server.cpp
  storage/storage.cpp
)
target_include_directories(http_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(http_core PUBLIC nlohmann_json::nlohmann_json Threads::Threads)
target_compile_options(http_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(server main.cpp)
target_link_libraries(server PRIVATE http_core)
target_compile_options(server PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
  find_package(GTest REQUIRED)

  function(add_http_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE http_core GTest::gtest GTest::gtest_main)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 90)
  endfunction()

  add_http_test(test_parser tests/test_parser.cpp)
  add_http_test(test_handler tests/test_handler.cpp)
  add_http_test(test_storage tests/test_storage.cpp)
  add_http_test(test_config tests/test_config.cpp)
  add_http_test(test_pool tests/test_pool.cpp)
  add_http_test(test_pipeline tests/test_pipeline.cpp)

  # Отдельный интеграционный бинарник: ./build/race_test [port] [clients] [increments].
  # По умолчанию 8080 1000 100; сервер должен быть уже запущен.
  add_executable(race_test tests/race_test.cpp)
  target_link_libraries(race_test PRIVATE http_core)
  target_compile_options(race_test PRIVATE -Wall -Wextra -Wpedantic)

  # Поднимает сервер как дочерний процесс, отправляет пачку запросов в
  # keep-alive-соединения, шлёт SIGTERM и проверяет, что все ответы дошли.
  add_executable(graceful_test tests/graceful_test.cpp)
  target_link_libraries(graceful_test PRIVATE http_core)
  target_compile_options(graceful_test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME graceful COMMAND graceful_test $<TARGET_FILE:server>)
  set_tests_properties(graceful PROPERTIES TIMEOUT 120)
endif()
