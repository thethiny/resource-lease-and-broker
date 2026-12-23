cmake_minimum_required(VERSION 3.20)
project(AgentResourceBroker LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static runtime: the exes run on their own, no VC++ redistributable needed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_compile_options(/W4 /utf-8 /permissive-)

# The release version: this one for a local build, the tag's in CI (-DBROKER_VERSION=1.2.0; a CI build that isn't a
# tag is 0.0.0, which never checks for updates on its own). Raise it with each version commit.
set(BROKER_VERSION "1.1.0" CACHE STRING "Release version")

add_library(BrokerCore STATIC
	src/Core/Json.cpp
	src/Core/Format.cpp
	src/Core/LeaseBook.cpp
	src/Core/Protocol.cpp
	src/Core/Config.cpp
	src/Core/Pattern.cpp
	src/Core/GameMode.cpp
	src/Core/PathList.cpp
	src/Core/Version.cpp
)

add_library(BrokerPlatform STATIC
	src/Platform/WinSystem.cpp
	src/Platform/Pipe.cpp
	src/Platform/Sampler.cpp
	src/Platform/Jobs.cpp
	src/Platform/Docker.cpp
)
target_link_libraries(BrokerPlatform PUBLIC BrokerCore)

# A Windows program (no console window when it starts with Windows), entered at wmain.
add_executable(AgentResourceBroker WIN32 src/Broker/Main.cpp src/Broker/Broker.cpp src/Broker/Dialog.cpp src/Broker/Setup.cpp
	src/Broker/Updater.cpp src/App.rc src/App.manifest)
target_link_libraries(AgentResourceBroker PRIVATE BrokerPlatform shell32 ole32 psapi comctl32 windowscodecs msimg32 dwmapi winhttp bcrypt)
target_compile_definitions(AgentResourceBroker PRIVATE BROKER_VERSION="${BROKER_VERSION}")
target_link_options(AgentResourceBroker PRIVATE /ENTRY:wmainCRTStartup)

add_executable(AgentLease src/Client/Main.cpp src/Client/Client.rc)
target_link_libraries(AgentLease PRIVATE BrokerPlatform)

add_executable(CoreTests tests/CoreTests.cpp)
target_link_libraries(CoreTests PRIVATE BrokerCore)

add_executable(FakeLoad tests/FakeLoad.cpp)

enable_testing()
add_test(NAME CoreTests COMMAND CoreTests)
