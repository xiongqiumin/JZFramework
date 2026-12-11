set(JZBLE_SOURCES    
    JZBLEDeviceInfo.cpp
    JZBLEDeviceInfo.h
    JZBluetoothUuid.cpp
    JZBluetoothUuid.h
    JZLowEnergyCharacteristic.cpp
    JZLowEnergyCharacteristic.h
    JZLowEnergyDescriptor.cpp
    JZLowEnergyDescriptor.h
    JZBleDriver.cpp
    JZBleDriver.h
    JZBLEController.h
    JZBLEController.cpp
    JZBLEPeripheral.h
    JZBLEPeripheral.cpp
    JZBLEService.h
    JZBLEService.cpp
    JZBLEDeviceDiscoveryAgent.h
    JZBLEDeviceDiscoveryAgent.cpp
)

# 平台驱动
if(ESP_PLATFORM)
    list(APPEND JZBLE_SOURCES JZBleDriverEsp32.cpp)
endif()

# Windows 后端(基于 C++/WinRT)。它不受本模块作用域限制: JZBle 模块只在 WIN32 下被加入模块列表。
if(WIN32)
    list(APPEND JZBLE_SOURCES
        JZBleDriverWindows.h
        JZBleDriverWindows.cpp
    )
endif()

convert_to_abs_paths(JZBLE_SOURCES)

# 添加到目标
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZBLE_SOURCES})
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

if(WIN32)
    # C++/WinRT 投影头从 SDK 10.0.17134 起随 SDK 提供，且要 VS2017+(/std:c++17)。
    # 本机 VS2015 / SDK 10.0.10240 不满足 ⇒ JZBleDriverWindows.cpp 走文件里的空实现，
    # 不加 /std:c++17、也不链 WindowsApp.lib。
    set(JZ_BLE_WINDOWS_HAS_CXXWINRT 0)
    if(MSVC_VERSION GREATER_EQUAL 1910 AND CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
        if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION VERSION_GREATER_EQUAL "10.0.17134")
            set(JZ_BLE_WINDOWS_HAS_CXXWINRT 1)
        endif()
    endif()

    if(JZ_BLE_WINDOWS_HAS_CXXWINRT)
        # 核心库其余部分仍是 C++14 ⇒ 只对这一个源文件放开标准（覆盖点在命令行靠后位置）。
        set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/JZBleDriverWindows.cpp"
            PROPERTIES
                COMPILE_OPTIONS "/std:c++17"
                COMPILE_DEFINITIONS "JZ_BLE_WINDOWS_HAS_CXXWINRT=1")
        # WinRT 激活/异步/蓝牙接口的统一导入库(SDK 自带)
        target_link_libraries(${JZ_MODULE_TARGET} PRIVATE WindowsApp.lib)
    endif()
endif()