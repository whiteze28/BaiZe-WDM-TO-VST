cmake_minimum_required(VERSION 3.20)
project(BaiZeEndpointRenamer LANGUAGES CXX)

# GUI-subsystem exe: no console window flashes when the logon task runs it.
add_executable(BaiZeEndpointRenamer WIN32 main.cpp)

target_compile_options(BaiZeEndpointRenamer PRIVATE /utf-8)

target_link_libraries(BaiZeEndpointRenamer PRIVATE
    ole32 propsys mmdevapi advapi32)
