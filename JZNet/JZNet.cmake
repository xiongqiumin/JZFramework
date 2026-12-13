if(EMSCRIPTEN)
    # ---- 浏览器(WASM): 只有客户端, 传输层换成 fetch / WebSocket ----
    # 不做: 裸 TCP、UDP、所有监听服务端(Http/WS/MQTT/TCP)、MQTT 客户端、
    #       自定义加密包(JZNetPacketProcessor 依赖 OpenSSL)、文件传输。
    # JZNetObject.cpp(Windows, mongoose socket)不编, 由 JZNetObjectBrowser.cpp 顶上。
    # mongoose.c 仍然编, 但只当**协议解析库**(MG_ENABLE_SOCKET=0):
    #   JZNetworkAccessManager 用 mg_http_parse 解析自己收到的原始响应字节。
    set(JZNET_SOURCES
        JZNetObjectBrowser.cpp
        JZUrl.cpp
        JZUrl.h
        JZNetworkRequest.cpp
        JZNetworkRequest.h
        JZNetworkReply.cpp
        JZNetworkReply.h
        JZNetworkAccessManager.cpp
        JZNetworkAccessManager.h
        JZNetworkCookie.cpp
        JZNetworkCookie.h
        JZWebSocket.cpp
        JZWebSocket.h
        JZNetObject.h
        JZNetPacket.h
        mongoose.c
        mongoose.h
    )
    convert_to_abs_paths(JZNET_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZNET_SOURCES})
    target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
    # 与 Windows 侧的头文件布局保持一致: mongoose 头在两边都要看到同一个 MG_ENABLE_SOCKET
    target_compile_definitions(${JZ_MODULE_TARGET} PUBLIC MG_ENABLE_SOCKET=0)
    message(STATUS "[JZNet] EMSCRIPTEN -> 只编 HTTP(fetch) + WebSocket 客户端")
    return()
endif()

set(JZNET_SOURCES
    JZNetObject.cpp
    JZNetObject.h
	JZUrl.cpp
	JZUrl.h
	JZTcpSocket.cpp
	JZTcpSocket.h
	JZTcpServer.cpp
	JZTcpServer.h
	JZUdpSocket.cpp
	JZUdpSocket.h
    JZNetClient.cpp
    JZNetClient.h
    JZNetPacket.cpp
    JZNetPacket.h
    JZNetPacketProcessor.cpp
    JZNetPacketProcessor.h
    JZNetServer.cpp
    JZNetServer.h
    JZNetFileTrans.cpp
    JZNetFileTrans.h
    JZNetworkAccessManager.cpp
    JZNetworkAccessManager.h
    JZNetworkRequest.h
    JZNetworkRequest.cpp
    JZNetworkReply.h
    JZNetworkReply.cpp
    JZNetworkCookie.h
    JZNetworkCookie.cpp
	JZWebSocket.cpp
    JZWebSocket.h
	JZWebSocketServer.cpp
	JZWebSocketServer.h
	JZMqttClient.h
    JZMqttClient.cpp
    JZMqttServer.h
    JZMqttServer.cpp
	JZMqttPacket.cpp
	JZMqttPacket.h
	JZTxClient.cpp
	JZTxClient.h
    JZNetworkInterface.h
    JZNetworkInterface.cpp
    JZLocalSocketClient.cpp
    JZLocalSocketClient.h
    JZLocalSocketServer.cpp
    JZLocalSocketServer.h
    JZLocalSocketThread.cpp
    JZLocalSocketThread.h
    JZLocalSocketUnix.h
    mongoose.h    
    mongoose.c
)
convert_to_abs_paths(JZNET_SOURCES)

# 添加到目标
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZNET_SOURCES})
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

# Windows: 需要 iphlpapi.lib (GetAdaptersAddresses)
if(WIN32)
    target_link_libraries(${JZ_MODULE_TARGET} PRIVATE iphlpapi)
endif()