cmake_minimum_required(VERSION 3.16)
set(version_file "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${version_file}")
file(READ "${version_file}" app_version)
string(STRIP "${app_version}" app_version)
project(frame-mic-tuner VERSION "${app_version}" LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# SteamVR に同梱の OpenVR ライブラリ（Frame の SteamOS 上のパス）
set(OPENVR_LIB_DIR "/opt/steamvr/bin/linuxarm64" CACHE PATH "libopenvr_api.so のあるディレクトリ")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(VULKAN REQUIRED IMPORTED_TARGET vulkan)
# 声のチェックの録音・再生（pw_stream）
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)

# Embed the launcher PNG so previews and the VR panel work without installed assets.
set(app_icon "${CMAKE_CURRENT_SOURCE_DIR}/contrib/icons/frame-mic-tuner-256.png")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${app_icon}")
file(READ "${app_icon}" app_icon_hex HEX)
string(REGEX REPLACE "(..)" "0x\\1," app_icon_bytes "${app_icon_hex}")
configure_file(src/app_icon_png.h.in app_icon_png.h @ONLY)

add_executable(frame-mic-tuner
  src/main.cpp
  src/config.cpp
  src/json.cpp
  src/command.cpp
  src/mic_state.cpp
  src/mic_worker.cpp
  src/outputs.cpp
  src/output_sync.cpp
  src/self_test_outputs.cpp
  src/mic_panel.cpp
  src/theme.cpp
  src/voice_check.cpp
  src/filter_host.cpp
  src/voice_export.cpp
  src/keep_awake.cpp
  src/vr_overlay.cpp
  src/vk_texture.cpp
  src/draw.cpp
  src/i18n.cpp
  vendor/frame-updater/cpp/update_check.cpp
  # 共通の UI 部品（色・寸法・切り替え・ボタン・カード・一番下の行）
  vendor/frame-ui/cpp/frame_ui.cpp
)
target_include_directories(frame-mic-tuner PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}" third_party/openvr vendor/frame-updater/cpp vendor/frame-ui/cpp)
target_compile_options(frame-mic-tuner PRIVATE -Wall -Wextra)
# Keep Release's normal speed optimization while dropping unused code/data and
# allowing cross-file optimization. Do not change audio floating-point semantics.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(frame-mic-tuner PRIVATE
    $<$<CONFIG:Release>:-ffunction-sections;-fdata-sections>)
  target_link_options(frame-mic-tuner PRIVATE $<$<CONFIG:Release>:-Wl,--gc-sections>)
endif()
include(CheckIPOSupported)
check_ipo_supported(RESULT FRAME_MIC_IPO_SUPPORTED OUTPUT FRAME_MIC_IPO_ERROR)
if(FRAME_MIC_IPO_SUPPORTED)
  set_property(TARGET frame-mic-tuner PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()
# --version、パネルの版表示、更新チェックで使う版
set_property(SOURCE src/main.cpp APPEND PROPERTY COMPILE_DEFINITIONS FRAME_MIC_TUNER_VERSION="${PROJECT_VERSION}")
target_link_libraries(frame-mic-tuner PRIVATE
  PkgConfig::CAIRO
  PkgConfig::FREETYPE
  PkgConfig::FONTCONFIG
  PkgConfig::VULKAN
  PkgConfig::PIPEWIRE
  ${CMAKE_DL_LIBS}
  Threads::Threads
  "${OPENVR_LIB_DIR}/libopenvr_api.so"
)
# ビルドした実行ファイルをそのまま配布するので、最初からインストール時の RPATH を使う
set_target_properties(frame-mic-tuner PROPERTIES
  BUILD_WITH_INSTALL_RPATH TRUE
  INSTALL_RPATH "${OPENVR_LIB_DIR}"
)

install(TARGETS frame-mic-tuner RUNTIME DESTINATION bin)

# 一定の雑音だけを引くノイズ除去（LADSPA プラグイン。別プロセスの PipeWire filter-chain が読む）
add_library(frame-mic-denoise MODULE src/denoise/fft-legacy/ladspa_denoise.cpp src/denoise/fft-legacy/spectral_denoiser.cpp)
set_target_properties(frame-mic-denoise PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
target_include_directories(frame-mic-denoise PRIVATE src)
target_compile_options(frame-mic-denoise PRIVATE -Wall -Wextra)

add_library(frame-mic-fft-v2 MODULE src/denoise/fft-v2/ladspa_denoise.cpp src/denoise/fft-v2/spectral_denoiser.cpp)
set_target_properties(frame-mic-fft-v2 PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
target_compile_options(frame-mic-fft-v2 PRIVATE -Wall -Wextra)

add_library(frame-mic-fft-v3 MODULE src/denoise/fft-v3/ladspa_denoise.cpp src/denoise/fft-v3/spectral_denoiser.cpp)
set_target_properties(frame-mic-fft-v3 PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
target_compile_options(frame-mic-fft-v3 PRIVATE -Wall -Wextra)

set(rnnoise "${CMAKE_CURRENT_SOURCE_DIR}/src/denoise/xiphrnn/rnnoise")
set(RNNOISE_MODEL "${rnnoise}/model/weights_blob.bin")
file(SIZE "${RNNOISE_MODEL}" rnnoise_model_size)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RNNOISE_MODEL}")
configure_file(src/denoise/xiphrnn/model.S.in xiphrnn-model.S @ONLY)
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/xiphrnn-model.S" PROPERTIES OBJECT_DEPENDS "${RNNOISE_MODEL}")
add_library(frame-mic-xiphrnn MODULE
  src/denoise/xiphrnn/ladspa_xiphrnn.cpp "${CMAKE_CURRENT_BINARY_DIR}/xiphrnn-model.S"
  ${rnnoise}/src/denoise.c
  ${rnnoise}/src/rnn.c
  ${rnnoise}/src/pitch.c
  ${rnnoise}/src/kiss_fft.c
  ${rnnoise}/src/celt_lpc.c
  ${rnnoise}/src/nnet.c
  ${rnnoise}/src/nnet_default.c
  ${rnnoise}/src/rnnoise_model.c
  ${rnnoise}/src/parse_lpcnet_weights.c
  ${rnnoise}/src/rnnoise_tables.c
)
set_target_properties(frame-mic-xiphrnn PROPERTIES PREFIX "" C_STANDARD 99 C_STANDARD_REQUIRED TRUE
                      C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden)
target_include_directories(frame-mic-xiphrnn PRIVATE "${rnnoise}/include" "${rnnoise}/src")
target_compile_definitions(frame-mic-xiphrnn PRIVATE RNNOISE_BUILD RNNOISE_EXPORT= USE_WEIGHTS_FILE DISABLE_DEBUG_FLOAT
                           FRAME_MIC_RNNOISE_MODEL_SIZE=${rnnoise_model_size})
target_compile_options(frame-mic-xiphrnn PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra>)
target_link_libraries(frame-mic-xiphrnn PRIVATE m)

add_library(frame-mic-live-noise MODULE src/denoise/ladspa_live_noise.cpp)
set_target_properties(frame-mic-live-noise PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
target_compile_options(frame-mic-live-noise PRIVATE -Wall -Wextra)
target_link_libraries(frame-mic-live-noise PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

include(CTest)
if(BUILD_TESTING)
  add_executable(live-noise-test tests/live_noise_test.cpp)
  target_compile_options(live-noise-test PRIVATE -Wall -Wextra)
  target_link_libraries(live-noise-test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME live-noise-switch COMMAND live-noise-test $<TARGET_FILE:frame-mic-live-noise>)
  set_tests_properties(live-noise-switch PROPERTIES ENVIRONMENT "LADSPA_PATH=$<TARGET_FILE_DIR:frame-mic-live-noise>")
  add_library(live-noise-test-filters MODULE tests/live_noise_test_filters.cpp)
  set_target_properties(live-noise-test-filters PROPERTIES PREFIX "" OUTPUT_NAME "frame-mic-fft-v2"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/live-noise-test-filters")
  add_custom_command(TARGET live-noise-test-filters POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink
    $<TARGET_FILE_NAME:live-noise-test-filters> $<TARGET_FILE_DIR:live-noise-test-filters>/frame-mic-denoise.so)
  add_dependencies(live-noise-test live-noise-test-filters)
  add_test(NAME live-noise-failover COMMAND live-noise-test $<TARGET_FILE:frame-mic-live-noise> --failover)
  set_tests_properties(live-noise-failover PROPERTIES ENVIRONMENT "LADSPA_PATH=$<TARGET_FILE_DIR:live-noise-test-filters>")
  add_test(NAME self-test COMMAND frame-mic-tuner --self-test)
  add_executable(command-test tests/command_test.cpp src/command.cpp)
  target_include_directories(command-test PRIVATE src)
  target_compile_options(command-test PRIVATE -Wall -Wextra)
  add_test(NAME command COMMAND command-test)
  set_tests_properties(command PROPERTIES TIMEOUT 5)
  add_executable(rgba-test tests/rgba_test.cpp src/draw.cpp)
  target_include_directories(rgba-test PRIVATE src)
  target_link_libraries(rgba-test PRIVATE PkgConfig::CAIRO PkgConfig::FREETYPE PkgConfig::FONTCONFIG)
  target_compile_options(rgba-test PRIVATE -Wall -Wextra)
  if(FRAME_MIC_IPO_SUPPORTED)
    set_property(TARGET rgba-test PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
  endif()
  add_test(NAME rgba COMMAND rgba-test)
  add_executable(denoise-test tests/denoise_test.cpp src/denoise/fft-legacy/spectral_denoiser.cpp)
  target_include_directories(denoise-test PRIVATE src)
  target_compile_options(denoise-test PRIVATE -Wall -Wextra)
  add_test(NAME denoise COMMAND denoise-test)
  add_executable(ladspa-denoise-test tests/ladspa_denoise_test.cpp)
  target_include_directories(ladspa-denoise-test PRIVATE src)
  target_compile_options(ladspa-denoise-test PRIVATE -Wall -Wextra)
  target_link_libraries(ladspa-denoise-test PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME ladspa-denoise COMMAND ladspa-denoise-test
    $<TARGET_FILE:frame-mic-denoise> $<TARGET_FILE:frame-mic-fft-v2> $<TARGET_FILE:frame-mic-xiphrnn>)
  add_test(NAME fft-v2-adaptation COMMAND ladspa-denoise-test
    --fft-v2-adaptation $<TARGET_FILE:frame-mic-fft-v2>)
  add_test(NAME fft-v2-cold-silence COMMAND ladspa-denoise-test
    --fft-v2-cold-silence $<TARGET_FILE:frame-mic-fft-v2>)
  add_test(NAME ladspa-denoise-fft-v3 COMMAND ladspa-denoise-test
    $<TARGET_FILE:frame-mic-denoise> $<TARGET_FILE:frame-mic-fft-v3>)
  add_test(NAME fft-v3-cold-modulation COMMAND ladspa-denoise-test
    --cold-modulation $<TARGET_FILE:frame-mic-fft-v3>)
  add_test(NAME fft-v3-motor-airflow COMMAND ladspa-denoise-test
    --motor-airflow $<TARGET_FILE:frame-mic-fft-v3>)
  add_test(NAME fft-v3-fan-reentry COMMAND ladspa-denoise-test
    --fan-reentry $<TARGET_FILE:frame-mic-fft-v3>)
  add_test(NAME fft-v3-noise-memory COMMAND ladspa-denoise-test
    --noise-memory $<TARGET_FILE:frame-mic-fft-v3>)

  add_executable(fft-v3-benchmark tests/fft_v3_benchmark.cpp)
  target_include_directories(fft-v3-benchmark PRIVATE src)
  target_compile_options(fft-v3-benchmark PRIVATE -Wall -Wextra)
  target_link_libraries(fft-v3-benchmark PRIVATE ${CMAKE_DL_LIBS})
  add_dependencies(fft-v3-benchmark frame-mic-fft-v3 frame-mic-fft-v2)
  add_executable(fft-v3-wav tests/denoise_wav.cpp src/denoise/fft-v3/spectral_denoiser.cpp)
  target_compile_definitions(fft-v3-wav PRIVATE FRAME_MIC_FFT_V3)
  target_include_directories(fft-v3-wav PRIVATE src)
  target_compile_options(fft-v3-wav PRIVATE -Wall -Wextra)
  # 試し聞き・測定用に wav を通す道具（リリースには入れない）
  add_executable(denoise-wav tests/denoise_wav.cpp src/denoise/fft-legacy/spectral_denoiser.cpp)
  target_include_directories(denoise-wav PRIVATE src)
  target_compile_options(denoise-wav PRIVATE -Wall -Wextra)
endif()

# The container drives the normal panel event loop through a test VR transport.
option(FRAME_MIC_AUDIO_LAB "Build the headless audio integration driver" OFF)
if(FRAME_MIC_AUDIO_LAB)
  get_target_property(lab_sources frame-mic-tuner SOURCES)
  get_target_property(lab_includes frame-mic-tuner INCLUDE_DIRECTORIES)
  get_target_property(lab_libraries frame-mic-tuner LINK_LIBRARIES)
  add_executable(audio-lab ${lab_sources})
  target_include_directories(audio-lab PRIVATE ${lab_includes})
  target_link_libraries(audio-lab PRIVATE ${lab_libraries})
  target_compile_definitions(audio-lab PRIVATE FRAME_MIC_AUDIO_LAB)
endif()
