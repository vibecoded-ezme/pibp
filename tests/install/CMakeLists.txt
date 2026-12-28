cmake_minimum_required(VERSION 3.17)
project(pibp_consumer LANGUAGES C CXX)

set(PIBP_REQUIRED_VERSION "" CACHE STRING "Optional find_package version to test")
if(PIBP_REQUIRED_VERSION)
  find_package(pibp ${PIBP_REQUIRED_VERSION} CONFIG REQUIRED)
else()
  find_package(pibp CONFIG REQUIRED)
endif()

if(TARGET pibp::shared)
  add_executable(c_consumer_shared c_consumer.c)
  target_link_libraries(c_consumer_shared PRIVATE pibp::shared)

  add_executable(cpp_consumer_shared cpp_consumer.cpp)
  target_link_libraries(cpp_consumer_shared PRIVATE pibp::shared)
endif()

if(TARGET pibp::static)
  add_executable(c_consumer_static c_consumer.c)
  target_link_libraries(c_consumer_static PRIVATE pibp::static)

  add_executable(cpp_consumer_static cpp_consumer.cpp)
  target_link_libraries(cpp_consumer_static PRIVATE pibp::static)
endif()
