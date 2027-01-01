# Qt Core transport only; neither archive is installed.
add_library(putgd_provider_exchange STATIC src/storage/worker/ProviderExchange.cpp)
target_link_libraries(putgd_provider_exchange PUBLIC putgd_core PRIVATE Qt6::Core)
add_library(putgd_worker_stdio STATIC src/storage/worker/WorkerStdio.cpp)
target_link_libraries(putgd_worker_stdio PUBLIC putgd_core PRIVATE Qt6::Core Threads::Threads)

# Only OAuth workers accept TCP callbacks. Keep these dependencies out of the resident.
find_package(OpenSSL 1.1.1 REQUIRED COMPONENTS Crypto)
add_library(putgd_oauth_loopback STATIC src/storage/worker/OAuthLoopback.cpp)
target_link_libraries(putgd_oauth_loopback PRIVATE putgd_core Qt6::Network OpenSSL::Crypto)

if(BUILD_TESTING)
  add_executable(test_oauth_loopback tests/unit/test_oauth_loopback.cpp)
  target_include_directories(test_oauth_loopback PRIVATE tests)
  target_link_libraries(test_oauth_loopback PRIVATE putgd_oauth_loopback putgd_core Qt6::Network Qt6::Test)
  add_test(NAME oauth_loopback COMMAND test_oauth_loopback)
endif()

# Only the network workers link this archive.
add_library(putgd_worker_http STATIC src/storage/worker/WorkerHttpClient.cpp)
target_link_libraries(putgd_worker_http PRIVATE putgd_core putgd_build_identity Qt6::Network)

if(BUILD_TESTING)
  add_executable(test_worker_http tests/unit/test_worker_http.cpp)
  target_link_libraries(test_worker_http PRIVATE putgd_worker_http putgd_core Qt6::Network Qt6::Test)
  add_test(NAME worker_http COMMAND test_worker_http)
endif()

# Credential coordination runs in the resident, with no worker network dependencies.
add_library(putgd_oauth_session STATIC src/storage/oauth/OAuthSessionCoordinator.cpp)
target_link_libraries(putgd_oauth_session PRIVATE putgd_core putgd_credentials Qt6::Core Threads::Threads)
