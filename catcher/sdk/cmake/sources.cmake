# Shared C ABI core: Windows (catcher/sdk/CMakeLists.txt) and Android
# (catcher/android/CMakeLists.txt) must compile the same three files.
#
# The platform decoder is deliberately NOT in this list:
#   Windows -> src/video_decode.cpp (D3D11VA)
#   Android -> src/video_decode_android.cpp (MediaCodec -> ANativeWindow)
#
# Paths are absolute because this file is included from two different binary
# directories (and CMAKE_CURRENT_LIST_DIR is this file's directory).
get_filename_component(CATCHER_SDK_SRC_DIR "${CMAKE_CURRENT_LIST_DIR}/../src" ABSOLUTE)

set(CATCHER_SHARED_SOURCES
    "${CATCHER_SDK_SRC_DIR}/catcher_api.cpp"
    "${CATCHER_SDK_SRC_DIR}/session_cross.cpp"
    "${CATCHER_SDK_SRC_DIR}/audio_decode.cpp"
)
