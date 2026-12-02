add_library(imgui STATIC
	imgui.cpp
	imgui_draw.cpp
	imgui_tables.cpp
	imgui_widgets.cpp
	backends/imgui_impl_dx11.cpp
	backends/imgui_impl_win32.cpp
)

target_include_directories(imgui
	PUBLIC
		${CMAKE_CURRENT_SOURCE_DIR}
		${CMAKE_CURRENT_SOURCE_DIR}/backends
)

target_link_libraries(imgui PUBLIC d3d11)

# Third-party code: the host target compiles with /W4 /WX, ImGui does not hold to that bar.
if(MSVC)
	target_compile_options(imgui PRIVATE /W3 /WX-)
endif()
