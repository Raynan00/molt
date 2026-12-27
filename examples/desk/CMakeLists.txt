add_executable(desk WIN32 main.cpp ui.cpp editor.cpp gfx.cpp audio.cpp voice.cpp demo.cpp desk.rc)
target_link_libraries(desk PRIVATE molt d2d1 d3d11 dcomp dwmapi dwrite dxgi imm32 ole32 shell32 user32)
target_include_directories(desk PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_include_directories(desk SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/clay" "${PROJECT_SOURCE_DIR}/third_party/miniaudio"
  "${PROJECT_SOURCE_DIR}/third_party/sherpa-onnx")
target_link_options(desk PRIVATE /MANIFEST:NO)  # desk.rc carries it
molt_embed(desk brains.hpp brains
  seed_brain=brains/seed_brain.cpp expenses=brains/expenses.cpp focus=brains/focus.cpp focus_earned=brains/focus_earned.cpp agenda=brains/agenda.cpp)
