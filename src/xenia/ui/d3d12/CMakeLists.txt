add_library(xenia-ui-d3d12 STATIC)
xe_platform_sources(xenia-ui-d3d12 ${CMAKE_CURRENT_SOURCE_DIR})
xe_shader_rules_dxbc(xenia-ui-d3d12 ${CMAKE_CURRENT_SOURCE_DIR}/../shaders)
# AMD FidelityFX SDK (FSR3) headers. Only the ABI declarations are compiled in -
# the implementation is loaded from AMD's runtime DLLs at runtime, see
# src/xenia/ui/d3d12/d3d12_fsr3.h.
target_include_directories(xenia-ui-d3d12 PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/FidelityFX-SDK/api/include
  ${PROJECT_SOURCE_DIR}/third_party/FidelityFX-SDK/upscalers/include
  ${PROJECT_SOURCE_DIR}/third_party/FidelityFX-SDK/framegeneration/include
)
target_link_libraries(xenia-ui-d3d12 PUBLIC xenia-base xenia-ui)
xe_target_defaults(xenia-ui-d3d12)

if(XENIA_BUILD_MISC)
  # D3D12 window demo
  add_executable(xenia-ui-window-d3d12-demo WIN32
    ${CMAKE_CURRENT_SOURCE_DIR}/../window_demo.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/d3d12_window_demo.cc
    ${PROJECT_SOURCE_DIR}/src/xenia/ui/windowed_app_main_win.cc
  )
  target_link_libraries(xenia-ui-window-d3d12-demo PRIVATE
    fmt imgui xenia-base xenia-ui xenia-ui-d3d12
  )
  xe_target_defaults(xenia-ui-window-d3d12-demo)
endif()
