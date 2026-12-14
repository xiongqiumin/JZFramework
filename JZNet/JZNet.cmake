if(EMSCRIPTEN)
    # ---- 浏览器(WASM): 传输只有 WebSocket(HTTP 走 fetch) ----
    # JZNetObject.cpp(Windows, mongoose socket)不编, 由 JZNetObjectBrowser.cpp 顶上:
    #   同一组类/事件, socket 与事件循环交给浏览器(WebSocket / fetch), 见 browser/jz_net_bridge.js。
    # JZNetClient / JZNetServer / 包协议都编进来:
    #   · JZNetClient 走 WebSocket(只有这一种后端, 见 JZNetTransport);
    #   · JZNetServer 只是"能编"—— 浏览器不能监听, listen() 一律失败并打提示;
    #   · 包协议(JZNetPacket + JZNetPacketProcessor)的加密在 wasm 下由 JZCore 的
    #     JZSha256.cpp / JZChaCha20Poly1305.cpp 走内置纯 C++ 实现顶上(无 OpenSSL)。
    # 不做: 裸 TCP、UDP、所有监听服务端(Http/WS/MQTT/TCP)、MQTT 客户端。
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
        JZNetClient.cpp
        JZNetClient.h
        JZNetServer.cpp
        JZNetServer.h
        JZNetPacket.cpp
        JZNetPacket.h
        JZNetPacketProcessor.cpp
        JZNetPacketProcessor.h
        JZNetFileTrans.cpp
        JZNetFileTrans.h
        mongoose.c
        mongoose.h
    )
    convert_to_abs_paths(JZNET_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZNET_SOURCES})
    target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
    # 与 Windows 侧的头文件布局保持一致: mongoose 头在两边都要看到同一个 MG_ENABLE_SOCKET
    target_compile_definitions(${JZ_MODULE_TARGET} PUBLIC MG_ENABLE_SOCKET=0)
    message(STATUS "[JZNet] EMSCRIPTEN -> HTTP(fetch) + WebSocket; 编 JZNetClient/JZNetServer/包协议(服务端 listen 不可用)")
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