cmake_minimum_required(VERSION 3.20)
project(dmrstream LANGUAGES C CXX)

# AMBE 编解码在运行时交给 md380-emu（ARM 静态二进制 + qemu-arm-static），
# 这里只编进 DMR 协议层的 Golay/BPTC/RS/LC/EMB/Sync 等模块。
add_executable(dmrstreamd
    dmrstreamd.cpp
    vendor/MMDVMHost/Golay24128.cpp
    vendor/MMDVMHost/Golay2087.cpp
    vendor/MMDVMHost/Hamming.cpp
    vendor/MMDVMHost/QR1676.cpp
    vendor/MMDVMHost/RS129.cpp
    vendor/MMDVMHost/BPTC19696.cpp
    vendor/MMDVMHost/DMRLC.cpp
    vendor/MMDVMHost/DMRFullLC.cpp
    vendor/MMDVMHost/DMREMB.cpp
    vendor/MMDVMHost/DMRSlotType.cpp
    vendor/MMDVMHost/Sync.cpp
    vendor/MMDVMHost/Utils.cpp
)
target_compile_features(dmrstreamd PRIVATE cxx_std_11)
install(TARGETS dmrstreamd DESTINATION sbin)
target_include_directories(dmrstreamd PRIVATE vendor/MMDVMHost)
if(CMAKE_EXE_LINKER_FLAGS MATCHES "-static")
    # OpenWrt 的全静态 libstdc++ 需要显式链接异常展开运行库。
    target_link_libraries(dmrstreamd PRIVATE gcc_eh gcc)
endif()
