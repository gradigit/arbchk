# IXWebSocket serves the tests as a loopback WebSocket server. The program
# itself does not use it: its streams run on native/src/ws_client.cpp.
set(USE_TLS ON CACHE BOOL "" FORCE)
set(USE_ZLIB OFF CACHE BOOL "" FORCE)
set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(ixwebsocket
  URL https://codeload.github.com/machinezone/IXWebSocket/tar.gz/3d9c87b546f2eb9ac42f4f5d213ea0f191181fe7
  URL_HASH SHA256=40f9f7a95505427aa45352119c39cb407c15a2474ac2ee778d414a89887d3ff7)
FetchContent_MakeAvailable(ixwebsocket)
