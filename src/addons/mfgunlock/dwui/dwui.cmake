# SPDX-License-Identifier: MIT
# 1.12.2 (item 4): the floating panel's own renderer (Direct2D + DirectWrite).
#
# The panel's pages are written against ReShade's ImGui API, which calls Dear ImGui through a function
# table. The floating window points that table at a second Dear ImGui (the same 1.92.5 ReShade's API
# is built on, MIT), compiled inside an anonymous namespace so that it shares no symbol with anything
# else in the module. That copy keeps ImGui's layout and input, but its drawing calls are recorded as
# shapes and text instead of triangles, and dwui_render.cpp draws them with Direct2D and DirectWrite.
#
# The copy is generated here from RenoDX's ReShade sources, with the hooks below added; nothing of
# Dear ImGui is kept in this repository. Every patch must apply, or configuration stops.

set(MFGUNLOCK_DWUI_IMGUI_SRC "${RENODX_SOURCE_DIR}/external/reshade/deps/imgui")
set(MFGUNLOCK_DWUI_TABLE_SRC "${RENODX_SOURCE_DIR}/external/reshade/source")
set(MFGUNLOCK_DWUI_GEN "${CMAKE_BINARY_DIR}/dwui_imgui")
set(MFGUNLOCK_DWUI_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(_mfgunlock_dwui_copy name)
  set(src "${MFGUNLOCK_DWUI_IMGUI_SRC}/${name}")
  if(NOT EXISTS "${src}")
    set(src "${MFGUNLOCK_DWUI_TABLE_SRC}/${name}")
  endif()
  if(NOT EXISTS "${src}")
    message(FATAL_ERROR "dwui: ${name} not found in RenoDX's ReShade")
  endif()
  set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}")
  file(READ "${src}" text)
  string(REPLACE "\r\n" "\n" text "${text}")
  set(_dwui_text "${text}" PARENT_SCOPE)
endfunction()

# Replaces `old` with `new` in _dwui_text; stops if `old` is not there exactly once.
function(_mfgunlock_dwui_patch name old new)
  string(FIND "${_dwui_text}" "${old}" first)
  string(FIND "${_dwui_text}" "${old}" last REVERSE)
  if(first EQUAL -1 OR NOT first EQUAL last)
    message(FATAL_ERROR "dwui: a patch for ${name} does not apply (Dear ImGui changed?):\n${old}")
  endif()
  string(REPLACE "${old}" "${new}" text "${_dwui_text}")
  set(_dwui_text "${text}" PARENT_SCOPE)
endfunction()

# Adds a hook call as the first statement of a function, given its signature line.
macro(_mfgunlock_dwui_hook name signature call)
  _mfgunlock_dwui_patch(${name} "${signature}\n{\n" "${signature}\n{\n    ${call}\n")
endmacro()

function(_mfgunlock_dwui_write name)
  set(out "${MFGUNLOCK_DWUI_GEN}/${name}")
  set(old "")
  if(EXISTS "${out}")
    file(READ "${out}" old)
  endif()
  if(NOT old STREQUAL _dwui_text)
    file(WRITE "${out}" "${_dwui_text}")
  endif()
endfunction()

file(MAKE_DIRECTORY "${MFGUNLOCK_DWUI_GEN}")
foreach(name IN ITEMS imgui_internal.h imgui.cpp imgui_widgets.cpp imgui_tables.cpp imstb_rectpack.h
                      imstb_textedit.h imstb_truetype.h imconfig.h imgui_function_table_19250.hpp
                      imgui_function_table_19250.cpp)
  _mfgunlock_dwui_copy(${name})
  _mfgunlock_dwui_write(${name})
endforeach()

# imgui.h: inside a namespace, operator new can't be declared; the standard placement new instead.
_mfgunlock_dwui_copy(imgui.h)
_mfgunlock_dwui_patch(imgui.h
"struct ImNewWrapper {};
inline void* operator new(size_t, ImNewWrapper, void* ptr) { return ptr; }
inline void  operator delete(void*, ImNewWrapper, void*)   {} // This is only required so we can use the symmetrical new()
#define IM_ALLOC(_SIZE)                     ImGui::MemAlloc(_SIZE)
#define IM_FREE(_PTR)                       ImGui::MemFree(_PTR)
#define IM_PLACEMENT_NEW(_PTR)              new(ImNewWrapper(), _PTR)
#define IM_NEW(_TYPE)                       new(ImNewWrapper(), ImGui::MemAlloc(sizeof(_TYPE))) _TYPE"
"// MFG Unlock (dwui): compiled inside a namespace, where operator new can't be declared.
#define IM_ALLOC(_SIZE)                     ImGui::MemAlloc(_SIZE)
#define IM_FREE(_PTR)                       ImGui::MemFree(_PTR)
#define IM_PLACEMENT_NEW(_PTR)              new(_PTR)
#define IM_NEW(_TYPE)                       new(ImGui::MemAlloc(sizeof(_TYPE))) _TYPE")
_mfgunlock_dwui_write(imgui.h)

# imgui_draw.cpp: the recording hooks (dwui_imgui.cpp). A hook that returns true has recorded the call.
_mfgunlock_dwui_copy(imgui_draw.cpp)
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddPolyline(const ImVec2* points, const int points_count, ImU32 col, ImDrawFlags flags, float thickness)"
  "if (DwHookPolyline(this, points, points_count, col, flags, thickness)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddConvexPolyFilled(const ImVec2* points, const int points_count, ImU32 col)"
  "if (DwHookFillPoly(this, points, points_count, col)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddConcavePolyFilled(const ImVec2* points, const int points_count, ImU32 col)"
  "if (DwHookFillPoly(this, points, points_count, col)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddLine(const ImVec2& p1, const ImVec2& p2, ImU32 col, float thickness)"
  "if (DwHookLine(this, p1, p2, col, thickness)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddRect(const ImVec2& p_min, const ImVec2& p_max, ImU32 col, float rounding, ImDrawFlags flags, float thickness)"
  "if (DwHookRect(this, p_min, p_max, col, rounding, flags, thickness)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddRectFilled(const ImVec2& p_min, const ImVec2& p_max, ImU32 col, float rounding, ImDrawFlags flags)"
  "if (DwHookRectFilled(this, p_min, p_max, col, rounding, flags)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddRectFilledMultiColor(const ImVec2& p_min, const ImVec2& p_max, ImU32 col_upr_left, ImU32 col_upr_right, ImU32 col_bot_right, ImU32 col_bot_left)"
  "if (DwHookRectFilledMultiColor(this, p_min, p_max, col_upr_left, col_upr_right, col_bot_right, col_bot_left)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddCircle(const ImVec2& center, float radius, ImU32 col, int num_segments, float thickness)"
  "if (DwHookCircle(this, center, radius, col, num_segments, thickness)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddCircleFilled(const ImVec2& center, float radius, ImU32 col, int num_segments)"
  "if (DwHookCircleFilled(this, center, radius, col, num_segments)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddImage(ImTextureRef tex_ref, const ImVec2& p_min, const ImVec2& p_max, const ImVec2& uv_min, const ImVec2& uv_max, ImU32 col)"
  "return;  // images are not drawn by the floating panel's renderer")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddImageQuad(ImTextureRef tex_ref, const ImVec2& p1, const ImVec2& p2, const ImVec2& p3, const ImVec2& p4, const ImVec2& uv1, const ImVec2& uv2, const ImVec2& uv3, const ImVec2& uv4, ImU32 col)"
  "return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawList::AddImageRounded(ImTextureRef tex_ref, const ImVec2& p_min, const ImVec2& p_max, const ImVec2& uv_min, const ImVec2& uv_max, ImU32 col, float rounding, ImDrawFlags flags)"
  "return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawListSplitter::Split(ImDrawList* draw_list, int channels_count)"
  "DwHookSplit(this, draw_list);")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawListSplitter::Merge(ImDrawList* draw_list)"
  "DwHookMerge(this, draw_list);")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImDrawListSplitter::SetCurrentChannel(ImDrawList* draw_list, int idx)"
  "DwHookSetChannel(this, draw_list, idx);")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImFont::RenderChar(ImDrawList* draw_list, float size, const ImVec2& pos, ImU32 col, ImWchar c, const ImVec4* cpu_fine_clip)"
  "if (DwHookChar(this, draw_list, size, pos, col, c, cpu_fine_clip)) return;")
_mfgunlock_dwui_hook(imgui_draw.cpp
  "void ImFont::RenderText(ImDrawList* draw_list, float size, const ImVec2& pos, ImU32 col, const ImVec4& clip_rect, const char* text_begin, const char* text_end, float wrap_width, ImDrawTextFlags flags)"
  "if (DwHookText(this, draw_list, size, pos, col, clip_rect, text_begin, text_end, wrap_width, flags)) return;")
_mfgunlock_dwui_write(imgui_draw.cpp)

# Adds the renderer to an addon target (both backends' .addon64).
function(mfgunlock_add_dwui target)
  set(imgui_tu "${MFGUNLOCK_DWUI_DIR}/dwui_imgui.cpp")
  target_sources(${target} PRIVATE "${imgui_tu}" "${MFGUNLOCK_DWUI_DIR}/dwui_fonts.cpp"
                                   "${MFGUNLOCK_DWUI_DIR}/dwui_render.cpp")
  target_compile_definitions(${target} PRIVATE MFGUNLOCK_DWUI)
  # Only the ImGui unit sees the generated copy; no other file can pick up its imgui.h by mistake.
  set_property(SOURCE "${imgui_tu}" TARGET_DIRECTORY ${target} APPEND PROPERTY INCLUDE_DIRECTORIES "${MFGUNLOCK_DWUI_GEN}")
  target_link_libraries(${target} PRIVATE d2d1 dwrite)
endfunction()
