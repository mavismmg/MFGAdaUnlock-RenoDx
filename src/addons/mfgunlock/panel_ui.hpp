// SPDX-License-Identifier: MIT
// Shared player-facing presentation. Styles are scoped to this addon only.
#pragma once
#include <deps/imgui/imgui.h>
#ifndef MFGUNLOCK_UI_PREVIEW
#include <include/reshade.hpp>
#endif
#include "backend_selection.hpp"
#include "backend_availability.hpp"  // 1.12.2 (item 3)
#include "live_switch.hpp"           // 1.12.2 (item 3)
#include "support_files.hpp"
#include "system_info.hpp"
#include "i18n/strings.hpp"
#include <algorithm>
#include <cstdio>
#include <cfloat>
#include <filesystem>
#include <cstring>
#include <string>
#include <shellapi.h>

namespace mfgunlock::ui {
// 1.10.0: the method once called XMX (a product name, never translated).
inline constexpr const char* kXemfgDlssgName = "XeMFG DLSS-G";
inline constexpr ImVec4 Accent{0.39f,0.84f,0.71f,1.f};
inline constexpr ImVec4 Muted{0.65f,0.72f,0.82f,1.f};
inline constexpr ImVec4 Warning{1.f,0.77f,0.35f,1.f};
inline constexpr ImVec4 Bright{.93f,.95f,.98f,1.f};
inline constexpr ImVec4 Danger{1.f,.48f,.45f,1.f};
// ReShade's blue: anything that is not a health status (green, yellow, red).
inline constexpr ImVec4 Selected{.165f,.29f,.47f,1.f};
inline constexpr ImVec4 SelectedLine{.29f,.47f,.72f,1.f};
inline constexpr const char* kName="MFG Unlock";
inline constexpr ImVec4 CardBg{.125f,.13f,.14f,1.f};
inline constexpr ImVec4 ControlBg{.095f,.1f,.108f,1.f};
inline constexpr ImVec4 Line{.25f,.27f,.29f,1.f};
inline float Scale() { return ImGui::GetFontSize()/16.f; }
// 1.12.2 (item 4, stage 1): the floating window's look (panel_window.inl): glass, translucent cards and
// controls over the game with light borders; the accents stay ReShade's blue, as in the tab.
inline bool& FloatingStyle() { static bool value=false; return value; }
inline ImVec4 Glass(float white,float alpha) { return ImVec4(white,white,white,alpha); }
inline ImVec4 AccentFill() { return FloatingStyle()?ImVec4(.173f,.365f,.62f,.92f):Selected; }  // #2c5d9e, the approved design
inline ImVec4 AccentLine() { return SelectedLine; }
inline ImVec4 CardFill() { return FloatingStyle()?Glass(1.f,.045f):CardBg; }
inline ImVec4 ControlFill() { return FloatingStyle()?Glass(0.f,.28f):ControlBg; }
inline ImVec4 LineColor() { return FloatingStyle()?Glass(1.f,.12f):Line; }
inline ImVec4 RaisedFill() { return FloatingStyle()?Glass(1.f,.08f):ImVec4(.16f,.17f,.18f,1); }
inline ImVec4 HoverFill() { return FloatingStyle()?Glass(1.f,.13f):ImVec4(.2f,.215f,.23f,1); }
// The floating window's approved design is drawn at 13 px text; Px(n) is n of its pixels at the window's font
// size, so the window keeps the design's proportions at any ReShade font size. Set by panel_window.inl.
inline float& FloatingEm() { static float value=1.f; return value; }
inline float& FloatingBase() { static float value=13.f; return value; }  // style.FontSizeBase for 13 px
inline float Px(float design) { return FloatingEm()*design; }
// ImGui's text size (a line's height) per design pixel of CSS font size: ascent + descent of the font
// with the Direct2D renderer (dwui), 1 in ReShade's ImGui. TextPx(n) is the size to draw n px text at.
inline float& FloatingLineScale() { static float value=1.f; return value; }
inline float TextPx(float design) { return Px(design)*FloatingLineScale(); }
// The renderer's semibold font (an ImFont* of its ImGui); null in ReShade's ImGui, which has one weight.
inline void*& FloatingSemibold() { static void* value=nullptr; return value; }
inline ImFont* SemiboldFont() { return FloatingStyle()?static_cast<ImFont*>(FloatingSemibold()):nullptr; }
// Text at one of the design's sizes (13 px is the body) and weights, in the floating window only.
// ImGui 1.92 takes the size before ReShade's scale, hence FloatingBase.
struct TextSize {
  bool pushed;
  explicit TextSize(float design_px,bool semibold=false):pushed(FloatingStyle()) {
    if(pushed) ImGui::PushFont(semibold?SemiboldFont():nullptr,FloatingBase()*design_px/13.f);
  }
  ~TextSize() { if(pushed) ImGui::PopFont(); }
  TextSize(const TextSize&)=delete; TextSize& operator=(const TextSize&)=delete;
};
// The semibold weight at the current size (floating window, Direct2D renderer only).
struct Semibold {
  bool pushed;
  explicit Semibold(bool on=true):pushed(on && SemiboldFont()!=nullptr) { if(pushed) ImGui::PushFont(SemiboldFont(),0.f); }
  ~Semibold() { if(pushed) ImGui::PopFont(); }
  Semibold(const Semibold&)=delete; Semibold& operator=(const Semibold&)=delete;
};
inline constexpr ImVec4 FloatingMuted{.663f,.714f,.784f,1.f};  // #a9b6c8
inline float BorderWidth() { return FloatingStyle()?(std::max)(1.25f,Px(1.5f)):(std::max)(1.5f,1.75f*Scale()); }
// 1.8.1: grey cards and controls on ReShade's own window background.
struct Theme {
  Theme() {
    const float scale=Scale();
    ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(.91f,.925f,.937f,1));
    ImGui::PushStyleColor(ImGuiCol_ChildBg,CardFill());
    ImGui::PushStyleColor(ImGuiCol_Border,LineColor());
    ImGui::PushStyleColor(ImGuiCol_FrameBg,ControlFill());
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,FloatingStyle()?Glass(0.f,.18f):ImVec4(.16f,.17f,.18f,1));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,FloatingStyle()?Glass(0.f,.12f):ImVec4(.19f,.2f,.215f,1));
    ImGui::PushStyleColor(ImGuiCol_CheckMark,AccentLine());
    ImGui::PushStyleColor(ImGuiCol_SliderGrab,AccentLine());
    ImGui::PushStyleColor(ImGuiCol_Button,RaisedFill());
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,HoverFill());
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,AccentFill());
    ImGui::PushStyleColor(ImGuiCol_Header,FloatingStyle()?Glass(1.f,.06f):RaisedFill());
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered,HoverFill());
    ImGui::PushStyleColor(ImGuiCol_HeaderActive,AccentFill());
    ImGui::PushStyleColor(ImGuiCol_Tab,CardFill());
    ImGui::PushStyleColor(ImGuiCol_TabHovered,HoverFill());
    ImGui::PushStyleColor(ImGuiCol_TabSelected,RaisedFill());
    ImGui::PushStyleColor(ImGuiCol_TabSelectedOverline,ImVec4(0,0,0,0));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled,Muted);
    ImGui::PushStyleColor(ImGuiCol_Separator,LineColor());
    // The floating window: the design's 8 px controls, 12 px cards with 14 px padding, 10 px gaps.
    const bool glass=FloatingStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,glass?Px(8.f):6.f*scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,glass?Px(12.f):9.f*scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,glass?ImVec2(Px(12.f),Px(7.f)):ImVec2(9.f*scale,5.f*scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,glass?ImVec2(Px(10.f),Px(10.f)):ImVec2(9.f*scale,6.f*scale));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,glass?ImVec2(Px(5.f),Px(4.f)):ImVec2(5.f*scale,5.f*scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,glass?ImVec2(Px(14.f),Px(14.f)):ImVec2(11.f*scale,9.f*scale));
    ImGui::PushStyleVar(ImGuiStyleVar_TabRounding,0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize,BorderWidth());
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,BorderWidth());
  }
  ~Theme() { ImGui::PopStyleVar(9); ImGui::PopStyleColor(20); }
};
inline void Tooltip(const char* text) {
  if(!text || !text[0] || !ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip|ImGuiHoveredFlags_AllowWhenDisabled)) return;
  if(ImGui::BeginTooltip()) {
    ImGui::PushTextWrapPos(ImGui::GetFontSize()*34.f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos(); ImGui::EndTooltip();
  }
}
inline void Description(const char* text) {
  TextSize size(12.f);
  ImGui::PushStyleColor(ImGuiCol_Text,FloatingStyle()?FloatingMuted:Muted); ImGui::TextWrapped("%s",text); ImGui::PopStyleColor();
}
// 1.13.1: what a setting does or uses, tight under its row, so it does not read as the next row's.
inline void Note(const char* text) {
  const float gap=ImGui::GetStyle().ItemSpacing.y;
  ImGui::SetCursorPosY(ImGui::GetCursorPosY()-gap*.8f);
  Description(text);
  ImGui::Dummy(ImVec2(0.f,0.f));
}
inline void Section(const char* title,const char* description=nullptr) {
  ImGui::Spacing();
  { TextSize size(14.f,true); ImGui::TextUnformatted(title); }
  if(description) {
    if(FloatingStyle()) ImGui::SetCursorPosY(ImGui::GetCursorPosY()-ImGui::GetStyle().ItemSpacing.y+Px(2.f));
    Description(description);
  }
}
// ReShade ImGui cards. Read-only overview cards explicitly reject input/focus.
struct Card {
  bool visible;
  Card(const char* id,ImGuiWindowFlags flags=0) {
    visible=ImGui::BeginChild(id,ImVec2(0,0),ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY|ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse|flags);
  }
  ~Card() { ImGui::EndChild(); ImGui::Spacing(); }
  explicit operator bool() const { return visible; }
};
struct NoNavigation {
  NoNavigation() { ImGui::PushItemFlag(ImGuiItemFlags_NoNav,true); }
  ~NoNavigation() { ImGui::PopItemFlag(); }
};
// Label left, control right, two equal columns. Help appears when hovering
// the label or the control, so rows stay aligned without per-row markers.
template<class F> void Setting(const char* id,const char* title,const char* description,F control) {
  const auto label=[&] {
    ImGui::AlignTextToFramePadding();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+(std::max)(1.f,ImGui::GetContentRegionAvail().x));
    ImGui::TextUnformatted(title); ImGui::PopTextWrapPos(); Tooltip(description);
  };
  if(ImGui::GetContentRegionAvail().x<ImGui::GetFontSize()*28.f) {
    label(); ImGui::SetNextItemWidth(-1); control(); Tooltip(description); return;
  }
  if(ImGui::BeginTable(id,2,ImGuiTableFlags_SizingStretchSame|ImGuiTableFlags_NoPadOuterX)) {
    ImGui::TableSetupColumn(T(Str::kSetting_754b),ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(T(Str::kControl_bf3e),ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableNextColumn(); label();
    ImGui::TableNextColumn(); ImGui::SetNextItemWidth(-1); control(); Tooltip(description); ImGui::EndTable();
  }
}
inline void Notice(const char* text,ImVec4 color=Warning) {
  ImGui::PushStyleColor(ImGuiCol_Text,color); ImGui::TextWrapped("%s",text); ImGui::PopStyleColor();
}
// A short choice shown whole, instead of a list to open. Fills the row.
// 1.13.1: `usable`: the first options that work here; the rest are drawn greyed.
inline bool Segmented(const char* id,int& value,const char* const* labels,int count,int usable=INT_MAX) {
  ImGui::PushID(id);
  // One item to the caller: a row's tooltip covers every option, not just the last.
  ImGui::BeginGroup();
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(0,0));
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,0.f);
  // 1.10.0: each option as wide as its label plus an even share of the rest ("XeMFG DLSS-G" did not fit a third).
  const float available=(std::max)(1.f,ImGui::GetContentRegionAvail().x),pad=ImGui::GetStyle().FramePadding.x*2.f;
  float widths[16]{},needed=0.f;
  for(int i=0;i<count && i<16;++i) { widths[i]=ImGui::CalcTextSize(labels[i],nullptr,true).x+pad; needed+=widths[i]; }
  const float extra=(available-needed)/float(count),scale=needed>available?available/needed:1.f;
  float offsets[17]{};
  for(int i=0;i<count && i<16;++i) { widths[i]=extra>0.f?widths[i]+extra:widths[i]*scale; offsets[i+1]=offsets[i]+widths[i]; }
  const float rounding=ImGui::GetStyle().FrameRounding,height=ImGui::GetFrameHeight();
  const auto start=ImGui::GetCursorScreenPos();
  const ImVec2 end(start.x+offsets[(std::min)(count,16)],start.y+height);
  auto* draw=ImGui::GetWindowDrawList();
  draw->AddRectFilled(start,end,ImGui::GetColorU32(ImGuiCol_FrameBg),rounding);
  bool changed=false;
  for(int i=0;i<count;++i) {
    if(i) ImGui::SameLine();
    const bool on=i==value;
    // The row's outer corners stay round, so the selection is drawn here and not by the button.
    if(on && FloatingStyle()) {  // the design's pill: 2 px inside the row, every corner round
      const float inset=Px(2.f);
      draw->AddRectFilled(ImVec2(start.x+offsets[i]+inset,start.y+inset),ImVec2(start.x+offsets[i]+widths[i]-inset,end.y-inset),
          ImGui::GetColorU32(AccentFill()),(std::max)(0.f,rounding-inset));
    } else if(on) {
      const ImVec2 min(start.x+offsets[i],start.y);
      const ImDrawFlags corners=count==1?ImDrawFlags_RoundCornersAll:i==0?ImDrawFlags_RoundCornersLeft:
          i==count-1?ImDrawFlags_RoundCornersRight:ImDrawFlags_RoundCornersNone;
      draw->AddRectFilled(min,ImVec2(min.x+widths[i],end.y),ImGui::GetColorU32(AccentFill()),rounding,corners);
    }
    ImGui::PushStyleColor(ImGuiCol_Button,ImVec4(0,0,0,0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,on?ImVec4(0,0,0,0):ImVec4(1,1,1,.07f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,on?ImVec4(0,0,0,0):ImVec4(1,1,1,.12f));
    ImGui::PushStyleColor(ImGuiCol_Text,on?Bright:Muted);
    Semibold weight(on);  // the design's selected option
    ImGui::BeginDisabled(i>=usable);
    if(ImGui::Button(labels[i],ImVec2(widths[i],height)) && !on) { value=i; changed=true; }
    ImGui::EndDisabled();
    ImGui::PopStyleColor(4);
  }
  ImGui::PopStyleVar(2);
  ImGui::EndGroup();
  draw->AddRect(start,end,ImGui::GetColorU32(ImGuiCol_Border),rounding,0,BorderWidth());
  ImGui::PopID();
  return changed;
}
// 1.10.0 (panel reformulation): an on/off switch instead of an On/Off list. One item, so the
// row's tooltip covers it.
inline bool Toggle(const char* id,bool& value) {
  const bool glass=FloatingStyle();  // the design's 44 x 24 switch with a 16 px knob
  const float height=glass?Px(24.f):ImGui::GetFrameHeight()*.8f,width=glass?Px(44.f):height*1.85f;
  const float y=ImGui::GetCursorPosY();
  ImGui::SetCursorPosY(y+(ImGui::GetFrameHeight()-height)*.5f);
  const auto at=ImGui::GetCursorScreenPos();
  const bool pressed=ImGui::InvisibleButton(id,ImVec2(width,height));
  if(pressed) value=!value;
  auto* draw=ImGui::GetWindowDrawList();
  const bool hovered=ImGui::IsItemHovered();
  const ImVec4 track=value?AccentFill():glass?Glass(0.f,.3f):ControlFill();
  draw->AddRectFilled(at,ImVec2(at.x+width,at.y+height),ImGui::GetColorU32(track),height*.5f);
  draw->AddRect(at,ImVec2(at.x+width,at.y+height),ImGui::GetColorU32(hovered?AccentLine():glass?Glass(1.f,.18f):LineColor()),height*.5f,0,glass?BorderWidth():BorderWidth()*.75f);
  const float radius=glass?Px(8.f):height*.5f-3.f*Scale();
  const float cx=value?at.x+width-height*.5f:at.x+height*.5f;
  const ImVec4 knobOff=glass?ImVec4(.604f,.651f,.714f,1):ImVec4(.42f,.44f,.47f,1);
  draw->AddCircleFilled(ImVec2(cx,at.y+height*.5f),radius,ImGui::GetColorU32(value?(glass?ImVec4(1,1,1,1):Bright):knobOff));
  return pressed;
}
// 1.12.2 (item 4): sliders. ReShade's tab keeps ImGui's; the floating window draws the design's: a thin
// rounded track, filled in the accent up to a round knob, and the value at the right, so nothing square
// breaks out of the rounded controls. Drag or click anywhere on the track. `log` maps it logarithmically.
inline bool GlassSlider(const char* label,double& value,double minimum,double maximum,bool integer,bool log,const char* format) {
  const char* hidden=std::strstr(label,"##");
  const std::string text(label,hidden?hidden-label:std::strlen(label));
  ImGui::PushID(label);
  const float width=ImGui::CalcItemWidth(),height=ImGui::GetFrameHeight();
  char shown[64];
  const auto print=[&](double v) {
    if(integer) std::snprintf(shown,sizeof(shown),format,static_cast<int>(v));
    else std::snprintf(shown,sizeof(shown),format,static_cast<float>(v));
  };
  print(minimum); float valueWidth=ImGui::CalcTextSize(shown).x;
  print(maximum); valueWidth=(std::max)(valueWidth,ImGui::CalcTextSize(shown).x);
  valueWidth+=Px(12.f);
  const float knob=Px(8.f),trackWidth=(std::max)(knob*4.f,width-valueWidth);
  const auto at=ImGui::GetCursorScreenPos();
  ImGui::InvisibleButton("##slider",ImVec2(trackWidth,height));
  const bool hovered=ImGui::IsItemHovered(),active=ImGui::IsItemActive();
  // Where along the track: the knob's centre runs from one radius in to one radius short of the end.
  const float x0=at.x+knob,x1=at.x+trackWidth-knob,span=(std::max)(1.f,x1-x0);
  const bool logarithmic=log && minimum>0.0;
  const auto toT=[&](double v) {
    if(maximum<=minimum) return 0.0;
    return logarithmic?std::log(v/minimum)/std::log(maximum/minimum):(v-minimum)/(maximum-minimum);
  };
  bool changed=false;
  if(active) {
    const double t=std::clamp(static_cast<double>((ImGui::GetIO().MousePos.x-x0)/span),0.0,1.0);
    double next=logarithmic?minimum*std::pow(maximum/minimum,t):minimum+t*(maximum-minimum);
    if(integer) next=std::round(next);
    next=std::clamp(next,minimum,maximum);
    if(next!=value) { value=next; changed=true; }
  }
  const float t=static_cast<float>(std::clamp(toT(value),0.0,1.0));
  const float cx=x0+span*t,cy=at.y+height*.5f,line=Px(4.f);
  auto* draw=ImGui::GetWindowDrawList();
  draw->AddRectFilled(ImVec2(x0-line*.5f,cy-line*.5f),ImVec2(x1+line*.5f,cy+line*.5f),ImGui::GetColorU32(Glass(1.f,.14f)),line*.5f);
  draw->AddRectFilled(ImVec2(x0-line*.5f,cy-line*.5f),ImVec2(cx,cy+line*.5f),ImGui::GetColorU32(AccentLine()),line*.5f);
  if(hovered||active) draw->AddCircleFilled(ImVec2(cx,cy),knob+Px(4.f),ImGui::GetColorU32(ImVec4(1,1,1,.08f)),24);
  draw->AddCircleFilled(ImVec2(cx,cy),knob,ImGui::GetColorU32(ImVec4(1,1,1,1)),24);
  print(value);
  const float textWidth=ImGui::CalcTextSize(shown).x;
  draw->AddText(ImVec2(at.x+width-textWidth,cy-ImGui::GetTextLineHeight()*.5f),ImGui::GetColorU32(Bright),shown);
  if(!text.empty()) {
    ImGui::SameLine(0,width-trackWidth+ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text.c_str());
  }
  ImGui::PopID();
  return changed;
}
inline bool SliderFloat(const char* label,float* value,float minimum,float maximum,const char* format="%.3f",ImGuiSliderFlags flags=0) {
  if(!FloatingStyle()) return ImGui::SliderFloat(label,value,minimum,maximum,format,flags);
  double v=*value;
  const bool changed=GlassSlider(label,v,minimum,maximum,false,(flags&ImGuiSliderFlags_Logarithmic)!=0,format);
  if(changed) *value=static_cast<float>(v);
  return changed;
}
inline bool SliderInt(const char* label,int* value,int minimum,int maximum,const char* format="%d",ImGuiSliderFlags flags=0) {
  if(!FloatingStyle()) return ImGui::SliderInt(label,value,minimum,maximum,format,flags);
  double v=*value;
  const bool changed=GlassSlider(label,v,minimum,maximum,true,(flags&ImGuiSliderFlags_Logarithmic)!=0,format);
  if(changed) *value=static_cast<int>(v);
  return changed;
}
// 1.12.0: the switch for any on/off, where ImGui's checkbox was. A visible label (text before "##")
// goes beside it and clicking it also switches.
inline bool CheckToggle(const char* label,bool* value) {
  const char* hidden=std::strstr(label,"##");
  const std::string text(label,hidden?hidden-label:std::strlen(label));
  ImGui::PushID(label);
  bool changed=Toggle("##switch",*value);
  if(!text.empty()) {
    ImGui::SameLine(0,ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text.c_str());
    if(ImGui::IsItemClicked()) { *value=!*value; changed=true; }
  }
  ImGui::PopID();
  return changed;
}
// A status under the control it belongs to: a dot (teal active, amber waiting or a problem,
// grey off) and the text, in a quiet box the width of the row.
inline void StatusChip(const char* text,ImVec4 dot=Muted) {
  if(!text || !text[0]) return;
  TextSize size(12.f);  // the design's 12 px notes, 8 px corners, 7 px dot
  const bool glass=FloatingStyle();
  const float pad=glass?Px(8.f):6.f*Scale(),dotSize=glass?Px(7.f):ImGui::GetFontSize()*.42f;
  const auto start=ImGui::GetCursorScreenPos();
  const float width=ImGui::GetContentRegionAvail().x;
  auto* draw=ImGui::GetWindowDrawList();
  // Measured first and drawn under the text, without channels: tables already split this list.
  const float textX=glass?pad*2.25f+dotSize:pad*3.f+dotSize,wrap=(std::max)(1.f,width-textX-pad);
  const float bottom=start.y+pad*2.f+ImGui::CalcTextSize(text,nullptr,false,wrap).y;
  // The floating window's are glass too (a darker, translucent well with a faint rim), as in its design.
  const float corner=glass?Px(8.f):5.f*Scale();
  draw->AddRectFilled(start,ImVec2(start.x+width,bottom),ImGui::GetColorU32(glass?Glass(0.f,.22f):ImVec4(.14f,.145f,.155f,1)),corner);
  draw->AddRect(start,ImVec2(start.x+width,bottom),ImGui::GetColorU32(glass?Glass(1.f,.08f):ImVec4(.21f,.22f,.235f,1)),corner);
  draw->AddCircleFilled(ImVec2(start.x+pad*(glass?1.25f:2.f)+dotSize*.5f,start.y+pad+ImGui::GetTextLineHeight()*.5f),dotSize*.5f,ImGui::GetColorU32(dot));
  ImGui::SetCursorScreenPos(ImVec2(start.x+textX,start.y+pad));
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+wrap);
  ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(.84f,.86f,.89f,1)); ImGui::TextUnformatted(text); ImGui::PopStyleColor();
  ImGui::PopTextWrapPos();
  ImGui::SetCursorScreenPos(ImVec2(start.x,bottom));
  ImGui::Dummy(ImVec2(width,0.f));
}
// 1.13.1: a setting that does nothing in this game or mode: greyed, with the reason under it (null: usable).
template<class F> void SettingOrLocked(const char* id,const char* title,const char* description,const char* reason,F control) {
  ImGui::BeginDisabled(reason!=nullptr);
  Setting(id,title,description,control);
  ImGui::EndDisabled();
  if(reason) StatusChip(reason);
}
// A collapsible group, with an optional amber tag at the right. Opens once by `openByDefault`; afterwards it keeps
// what the player chose. 1.13.1: drawn here, exactly as wide as the cards (ImGui's header sticks out of them on both
// sides), and a title too long for the row wraps.
inline bool SectionHeader(const char* title,bool openByDefault,const char* tag=nullptr) {
  const bool glass=FloatingStyle();
  auto* storage=ImGui::GetStateStorage();
  const ImGuiID id=ImGui::GetID(title);
  bool open=storage->GetInt(id,openByDefault?1:0)!=0;
  const float font=ImGui::GetFontSize(),padX=glass?Px(14.f):ImGui::GetStyle().FramePadding.x,padY=glass?Px(10.f):ImGui::GetStyle().FramePadding.y;
  const auto start=ImGui::GetCursorScreenPos();
  const float width=(std::max)(1.f,ImGui::GetContentRegionAvail().x),textX=padX+font+padX*.5f;
  // The tag: 11 px text, 2 x 7 px padding, 6 px corners.
  const float tagPadX=glass?Px(7.f):4.f*Scale(),tagPadY=glass?Px(2.f):2.f*Scale();
  ImVec2 tagSize(0.f,0.f);
  if(tag && tag[0]) { TextSize size(11.f); tagSize=ImGui::CalcTextSize(tag); }
  const float tagWidth=tagSize.x>0.f?tagSize.x+tagPadX*2.f:0.f;
  const float wrap=(std::max)(font,width-textX-padX-(tagWidth>0.f?tagWidth+padX:0.f));
  const float textHeight=ImGui::CalcTextSize(title,nullptr,false,wrap).y,height=textHeight+padY*2.f;
  ImGui::PushID(title);
  if(ImGui::InvisibleButton("##section_header",ImVec2(width,height))) { open=!open; storage->SetInt(id,open?1:0); }
  ImGui::PopID();
  const ImVec2 end(start.x+width,start.y+height);
  auto* draw=ImGui::GetWindowDrawList();
  const float corner=glass?Px(10.f):ImGui::GetStyle().FrameRounding;
  draw->AddRectFilled(start,end,ImGui::GetColorU32(ImGui::IsItemActive()?ImGuiCol_HeaderActive:
      ImGui::IsItemHovered()?ImGuiCol_HeaderHovered:ImGuiCol_Header),corner);
  // Keyboard navigation: the focused header keeps a visible outline.
  draw->AddRect(start,end,ImGui::GetColorU32(ImGui::IsItemFocused()?AccentLine():glass?Glass(1.f,.12f):LineColor()),corner,0,BorderWidth());
  // The arrow: right when closed, down when open.
  const float r=font*.28f; const ImVec2 c(start.x+padX+font*.4f,start.y+padY+ImGui::GetTextLineHeight()*.5f);
  const ImU32 ink=ImGui::GetColorU32(ImGuiCol_Text);
  if(open) draw->AddTriangleFilled(ImVec2(c.x-r,c.y-r*.6f),ImVec2(c.x+r,c.y-r*.6f),ImVec2(c.x,c.y+r*.8f),ink);
  else draw->AddTriangleFilled(ImVec2(c.x-r*.6f,c.y-r),ImVec2(c.x+r*.8f,c.y),ImVec2(c.x-r*.6f,c.y+r),ink);
  draw->AddText(ImGui::GetFont(),font,ImVec2(start.x+textX,start.y+padY),ink,title,nullptr,wrap);
  if(tagWidth>0.f) {
    TextSize size(11.f);
    const float x=end.x-padX-tagWidth,y=(start.y+end.y-tagSize.y)*.5f;
    const ImVec2 a(x,y-tagPadY),b(x+tagWidth,y+tagSize.y+tagPadY);
    draw->AddRectFilled(a,b,ImGui::GetColorU32(ImVec4(.95f,.70f,.25f,.10f)),glass?Px(6.f):3.f*Scale());
    draw->AddRect(a,b,ImGui::GetColorU32(ImVec4(.95f,.70f,.25f,.38f)),glass?Px(6.f):3.f*Scale(),0,glass?BorderWidth():BorderWidth()*.75f);
    draw->AddText(ImVec2(x+tagPadX,y),ImGui::GetColorU32(Warning),tag);
  }
  return open;
}
inline void Readout(const char* id,const char* title,const char* value,const char* tooltip=nullptr,ImVec4 color=Muted) {
  Setting(id,title,tooltip,[&] {
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text,color); ImGui::TextWrapped("%s",value); ImGui::PopStyleColor();
  });
}
// Advanced groups open in place, aligned with the rows around them. The ID
// is the label, identical to the CollapsingHeader it replaces.
inline bool Expander(const char* label) {
  ImGui::Separator();
  return ImGui::TreeNodeEx(label,ImGuiTreeNodeFlags_NoTreePushOnOpen|ImGuiTreeNodeFlags_SpanAvailWidth|ImGuiTreeNodeFlags_FramePadding);
}
// 1.8.1: the page tabs are taller than other controls. ImGui measures the bar and each
// tab from FramePadding, so it holds until EndTabs.
inline bool BeginTabs(const char* id) {
  const auto padding=ImGui::GetStyle().FramePadding;
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,ImVec2(padding.x,12.f*Scale()));
  const bool open=ImGui::BeginTabBar(id);
  if(!open) ImGui::PopStyleVar();
  return open;
}
inline void EndTabs() { ImGui::EndTabBar(); ImGui::PopStyleVar(); }
// Equal-width tabs that fill the row. Measure before BeginTabs.
inline float TabWidth(int count) {
  const float spacing=ImGui::GetStyle().ItemInnerSpacing.x;
  return (std::max)(1.f,float(int((ImGui::GetContentRegionAvail().x-spacing*float(count-1))/float(count))));
}
// ImGui draws tab labels left-aligned; leading spaces center them while
// "###label" keeps the tab ID independent of the padding.
inline bool TabItem(const char* label,float width) {
  const float pad=(width-ImGui::CalcTextSize(label).x)*.5f-ImGui::GetStyle().FramePadding.x;
  std::string text(pad>0.f?size_t(pad/ImGui::CalcTextSize(" ").x):0u,' ');
  text.append(label).append("###").append(label);
  ImGui::SetNextItemWidth(width);
  const bool open=ImGui::BeginTabItem(text.c_str());
  // Blue under the selected tab, a quiet line under the rest. ImGui only offers one on top.
  const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
  const float thickness=open?3.f*Scale():2.f*Scale();
  ImGui::GetWindowDrawList()->AddLine(ImVec2(min.x,max.y-thickness*.5f),ImVec2(max.x,max.y-thickness*.5f),
      ImGui::GetColorU32(open?AccentLine():LineColor()),thickness);
  return open;
}
// A row of equal-width buttons. Narrow windows stack them at full width.
class ButtonRow {
  int index{}; float width{}; bool stacked{};
public:
  explicit ButtonRow(int count) {
    const float spacing=ImGui::GetStyle().ItemSpacing.x,avail=ImGui::GetContentRegionAvail().x;
    stacked=avail<ImGui::GetFontSize()*11.f*float(count);
    width=stacked?-FLT_MIN:(avail-spacing*float(count-1))/float(count);
  }
  bool operator()(const char* label,const char* tooltip=nullptr) {
    // 1.13.1: a label wider than its share takes a row of its own instead of being cut.
    if(!stacked && ImGui::CalcTextSize(label,nullptr,true).x+ImGui::GetStyle().FramePadding.x*2.f>width) { stacked=true; width=-FLT_MIN; }
    if(index++ && !stacked) ImGui::SameLine();
    const bool pressed=ImGui::Button(label,ImVec2(width,0)); Tooltip(tooltip); return pressed;
  }
};
inline void StatusDot(ImVec4 color) {
  const float size=ImGui::GetFontSize()*.5f;
  const auto at=ImGui::GetCursorScreenPos();
  ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x+size*.5f,at.y+ImGui::GetTextLineHeight()*.5f),size*.5f,ImGui::GetColorU32(color));
  ImGui::Dummy(ImVec2(size,ImGui::GetTextLineHeight())); ImGui::SameLine(0,ImGui::GetStyle().ItemInnerSpacing.x);
}
inline void Centered(const char* text,ImVec4 color) {
  const float avail=ImGui::GetContentRegionAvail().x,width=ImGui::CalcTextSize(text).x;
  if(width<avail) ImGui::SetCursorPosX(ImGui::GetCursorPosX()+(avail-width)*.5f);
  ImGui::TextColored(color,"%s",text);
}
// 1.13.1: `compact` (floating window, pages other than General): one line, "2x · DLSS-G · Direct3D 12" and the state.
inline void Hero(const char* multiplier,const char* backend,const char* renderer,const char* state,bool active,bool compact=false) {
  const float right=ImGui::GetCursorPosX()+ImGui::GetContentRegionAvail().x;
  // The floating window's header already names it: "Status" there, as in the design.
  if(FloatingStyle()) {
    // "Status" at the left; the state at the right, a pill ending at the cards' right edge, centered on
    // the title's line: 7 px dot, 12 px text, 4 x 10 px padding, tinted by the state's color.
    const ImVec4 color=active?Accent:Warning;
    const auto start=ImGui::GetCursorScreenPos();
    const float row_right=start.x+ImGui::GetContentRegionAvail().x;
    float line=0.f;
    if(compact) {
      const std::string summary=std::string(multiplier)+" \xc2\xb7 "+backend+" \xc2\xb7 "+renderer;
      TextSize size(12.f); line=ImGui::GetTextLineHeight(); ImGui::TextColored(FloatingMuted,"%s",summary.c_str());
    } else { TextSize size(14.f,true); line=ImGui::GetTextLineHeight(); ImGui::TextUnformatted(T(Str::kStatus_f20f)); }
    TextSize size(12.f);
    const float dot=Px(7.f),gap=Px(6.f),padX=Px(10.f),padY=Px(4.f);
    const ImVec2 textSize=ImGui::CalcTextSize(state);
    const ImVec2 pill(padX+dot+gap+textSize.x+padX,textSize.y+padY*2.f);
    const float cy=start.y+line*.5f;
    const ImVec2 a(row_right-pill.x,cy-pill.y*.5f),b(row_right,cy+pill.y*.5f);
    auto* draw=ImGui::GetWindowDrawList();
    draw->AddRectFilled(a,b,ImGui::GetColorU32(ImVec4(color.x,color.y,color.z,.12f)),pill.y*.5f);
    draw->AddRect(a,b,ImGui::GetColorU32(ImVec4(color.x,color.y,color.z,.35f)),pill.y*.5f,0,BorderWidth());
    draw->AddCircleFilled(ImVec2(a.x+padX+dot*.5f,cy),dot*.5f,ImGui::GetColorU32(color),16);
    draw->AddText(ImVec2(a.x+padX+dot+gap,cy-textSize.y*.5f),ImGui::GetColorU32(color),state);
    // The row is as tall as the taller of the two.
    const float bottom=(std::max)(start.y+line,b.y);
    ImGui::SetCursorScreenPos(ImVec2(start.x,bottom+ImGui::GetStyle().ItemSpacing.y));
    ImGui::Dummy(ImVec2(0.f,0.f));
    if(compact) return;
  } else {
  ImGui::TextUnformatted(kName);
  const float stateWidth=ImGui::CalcTextSize(state).x+ImGui::GetFontSize()*.5f+ImGui::GetStyle().ItemInnerSpacing.x;
  if(ImGui::GetContentRegionAvail().x>stateWidth+ImGui::GetFontSize()*10.f) {
    ImGui::SameLine();
    ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(),right-stateWidth));
  }
  StatusDot(active?Accent:Warning);
  ImGui::PushTextWrapPos(); ImGui::TextColored(active?Accent:Warning,"%s",state); ImGui::PopTextWrapPos();
  }
  const char* values[]={multiplier,backend,renderer};
  const char* labels[]={T(Str::kMultiplier_bc06),T(Str::kBackend_b9ef),T(Str::kRenderer_391e)};
  // These are readouts, including the child-container item added by EndChild.
  // Keep real settings outside this scope so keyboard navigation still works.
  NoNavigation summaries;
  if(ImGui::GetContentRegionAvail().x<ImGui::GetFontSize()*26.f) {
    Card card("##compact_overview",ImGuiWindowFlags_NoInputs);
    if(ImGui::BeginTable("##compact_summary",2,ImGuiTableFlags_SizingStretchSame)) {
      for(int i=0;i<3;++i) {
        ImGui::TableNextColumn(); Description(labels[i]);
        ImGui::TableNextColumn(); ImGui::TextColored(Bright,"%s",values[i]);
      }
      ImGui::EndTable();
    }
    return;
  }
  const bool glass=FloatingStyle();
  if(glass) ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,ImVec2(Px(5.f),0.f));
  if(ImGui::BeginTable("##mfg_summary_cards",3,ImGuiTableFlags_SizingStretchSame|ImGuiTableFlags_NoPadOuterX)) {
    for(int i=0;i<3;++i) {
      ImGui::TableNextColumn(); ImGui::PushID(i);
      // The design's: 12 px padding, the value at 16 px over its 12 px label.
      const float height=glass?Px(12.f)*2.f+TextPx(16.f)+Px(4.f)+TextPx(12.f):
          ImGui::GetTextLineHeight()*2.f+ImGui::GetStyle().ItemSpacing.y+ImGui::GetStyle().WindowPadding.y*2;
      if(glass) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(Px(12.f),Px(12.f)));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(Px(10.f),Px(4.f)));
      }
      ImGui::BeginChild("summary",ImVec2(0,height),ImGuiChildFlags_Borders|ImGuiChildFlags_AlwaysUseWindowPadding,
          ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse|ImGuiWindowFlags_NoInputs);
      { TextSize size(16.f,true); Centered(values[i],Bright); }
      { TextSize size(12.f); Centered(labels[i],glass?FloatingMuted:Muted); }
      ImGui::EndChild();
      if(glass) ImGui::PopStyleVar(2);
      ImGui::PopID();
    }
    ImGui::EndTable();
  }
  if(glass) ImGui::PopStyleVar();
  ImGui::Spacing();
}
inline void BackendSelector() {
#ifdef MFGUNLOCK_NATIVE_XEMFG
  static bool saveFailed{};
  static const auto startup=backend::ReadMode();
  namespace ls=liveswitch;
  // 1.12.2 (item 3): DLSS-G and XMX may switch live; then the running one is the live choice.
  const auto running=startup==backend::Mode::XeMfg?startup
      :ls::XmxSelected(startup==backend::Mode::Xmx)?backend::Mode::Xmx:backend::Mode::DlssG;
  const auto stage=ls::Stage(ls::g_stage.load(std::memory_order_acquire));
  const bool switching=stage==ls::Stage::kStart||stage==ls::Stage::kReleasing||stage==ls::Stage::kConfirming;
  static bool liveAsked{}; static int blockedAt=-1;
  const auto selected=backend::Read(); const auto mode=backend::ReadMode(); int choice=int(mode);
  const int lastTarget=ls::g_last_target.load(std::memory_order_acquire);
  if(switching && lastTarget>=0) choice=lastTarget==int(ls::Target::kXmx)?int(backend::Mode::Xmx):int(backend::Mode::DlssG);
  Setting("##backend_selection",T(Str::kFrameGenerationMethod_fd2d),T(Str::kNvidiaDlssGNvidiaS_572e),[&] {
    const char* kMethods[] = {"DLSS-G","XeMFG",kXemfgDlssgName};
    if(Segmented("##backend",choice,kMethods,3) && !switching) {
      const auto picked=backend::Mode(choice);
      const bool pair=backend::active==backend::Kind::DlssG && running!=backend::Mode::XeMfg && picked!=backend::Mode::XeMfg;
      const auto block=ls::Block(ls::g_block.load(std::memory_order_acquire));
      blockedAt=-1;
      if(pair && block==ls::Block::kNone) {
        ls::g_request.store(picked==backend::Mode::Xmx?int(ls::Target::kXmx):int(ls::Target::kNvidia),std::memory_order_release);
        liveAsked=true; saveFailed=false;
      } else {
        saveFailed=!backend::SelectMode(picked);
        liveAsked=false;
        if(pair && block!=ls::Block::kSettingOff) blockedAt=int(block);
      }
    }
  });
  if(saveFailed) Notice(T(Str::kBackendChangeWasNotSaved_1275));
  if(selected==backend::Kind::Invalid) Notice(T(Str::kTheSavedBackendPreferenceIs_f36b));
  const char* const kNames[]={"DLSS-G","XeMFG",kXemfgDlssgName};
  if(liveAsked) {
    const int target=lastTarget<0?-1:lastTarget==int(ls::Target::kXmx)?int(backend::Mode::Xmx):int(backend::Mode::DlssG);
    const char* name=target<0?"":kNames[target];
    char text[512]{};
    switch(switching?ls::Outcome::kNone:ls::Outcome(ls::g_outcome.load(std::memory_order_acquire))) {
      case ls::Outcome::kSwitched: std::snprintf(text,sizeof(text),T(Str::kLiveSwitched_l4),name); break;
      case ls::Outcome::kSwitchedIdle: std::snprintf(text,sizeof(text),T(Str::kLiveSwitchedIdle_l5),name); break;
      case ls::Outcome::kReleaseTimeout: std::snprintf(text,sizeof(text),T(Str::kLiveReleaseTimeout_l6),name); break;
      case ls::Outcome::kRolledBack: std::snprintf(text,sizeof(text),T(Str::kLiveRolledBack_l7),name); break;
      case ls::Outcome::kNoFrames: std::snprintf(text,sizeof(text),"%s",T(Str::kLiveNoFrames_l8)); break;
      case ls::Outcome::kCallFailed: std::snprintf(text,sizeof(text),"%s",T(Str::kLiveCallFailed_l9)); break;
      default: if(switching||stage==ls::Stage::kIdle) std::snprintf(text,sizeof(text),T(Str::kLiveSwitching_l3),name); break;
    }
    if(text[0]) Notice(text);
  }
  // Back on NVIDIA's generator after XMX ran: XeFG's context has no known way to be destroyed (live_switch.hpp).
  if(const int mib=ls::g_xmx_freed_mib.load(std::memory_order_acquire); mib>=0 && !switching) {
    char text[512]{};
    std::snprintf(text,sizeof(text),T(Str::kLiveXefgStays_l20),mib);
    Notice(text);
  }
  if(!liveAsked && blockedAt>0) {
    static constexpr Str kReasons[]={Str::kLiveBlockXeMfg_l11,Str::kLiveBlockXeMfg_l11,Str::kLiveBlockXeMfg_l11,
        Str::kLiveBlockVulkan_l12,Str::kLiveBlockXmxFiles_l13,Str::kLiveBlockRtx2030_l14,Str::kLiveBlockForeign_l16,
        Str::kLiveBlockSaveVram_l15,Str::kLiveBlockGame_l18,Str::kLiveBlockOld_l19,Str::kLiveBlockHooks_l17};
    char text[512]{};
    std::snprintf(text,sizeof(text),T(Str::kLiveBlocked_l10),T(kReasons[std::clamp(blockedAt,0,int(std::size(kReasons))-1)]));
    Notice(text);
  }
  if(!liveAsked && (backend::Effective(selected)!=backend::active || mode!=running)) Notice(T(Str::kSavedRestartTheGameTo_1fe6));
  // 1.12.2 (item 3): the chosen method's files, before the restart (backend_availability.hpp).
  static backendfiles::Files files; static ULONGLONG probed=0;
  if(const ULONGLONG now=GetTickCount64(); probed==0 || now-probed>5000) { probed=now; files=backendfiles::Probe(backend::Directory()); }
  using backendfiles::Availability;
  const auto availability=backendfiles::Decide(backendfiles::Method(int(mode)),files);
  if(availability!=Availability::kReady) {
    constexpr const char* kBothIntelFiles="libxess_fg.dll, libxell.dll";  // file names, not translated
    const char* kNames[]={"DLSS-G","XeMFG",kXemfgDlssgName};
    const char* missing=availability==Availability::kMissingFg?"libxess_fg.dll":
                        availability==Availability::kMissingXell?"libxell.dll":kBothIntelFiles;
    char text[768];
    if(availability==Availability::kWrongFgVersion) std::snprintf(text,sizeof(text),"%s",T(Str::kMethodFilesWrongVersion_n144));
    else std::snprintf(text,sizeof(text),T(Str::kMethodFilesMissing_n143),kNames[int(mode)],missing);
    Notice(text);
  }
#endif
}
inline void RepositoryButton() {
  static bool failed{};
  if(ImGui::SmallButton(T(Str::kGithubRepository_31c6))) {
    failed=reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",
        L"https://github.com/mavismmg/MFGAdaUnlock-RenoDx",nullptr,nullptr,SW_SHOWNORMAL))<=32;
  }
  Tooltip(T(Str::kOpenTheMaintainedMfgadaunlockRepository_71c5));
  if(failed) Notice(T(Str::kCouldNotOpenTheBrowser_1362));
}
// 1.8.1: a problem the player should act on, with its evidence one click away.
class ProblemCard {
public:
  ProblemCard(const char* id,const char* title,ImVec4 color) {
    ImGui::PushStyleColor(ImGuiCol_Border,color);
    ImGui::BeginChild(id,ImVec2(0,0),ImGuiChildFlags_Borders|ImGuiChildFlags_AutoResizeY|ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::TextColored(color,"%s",title);
  }
  ~ProblemCard() { ImGui::EndChild(); ImGui::PopStyleColor(); ImGui::Spacing(); }
};
inline std::string& SupportMessage() { static std::string message; return message; }
inline void SaveSupportFiles(const std::string& report) {
  const auto saved=support::Save(backend::Directory(),report);
  auto& message=SupportMessage();
  if(!saved.ok) { message=T(Str::kCouldNotSaveTheSupport_c8bc); return; }
  ShellExecuteW(nullptr,L"open",saved.folder.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
  char text[1024];
  std::snprintf(text,sizeof(text),T(Str::kSupportSaved_u32),saved.folder.filename().string().c_str(),unsigned(saved.copied));
  message=text;
}
inline void SupportResult() { if(!SupportMessage().empty()) Description(SupportMessage().c_str()); }
template<class Report> void SupportActions(Report report) {
  ButtonRow actions(2);
  if(actions(T(Str::kSaveSupportFiles_u28),T(Str::kSaveSupportHelp_u29))) SaveSupportFiles(report());
  if(actions(T(Str::kCopyReport_u30),T(Str::kCopyReportHelp_u31))) ImGui::SetClipboardText(report().c_str());
  SupportResult();
}
// After a session without a clean exit. Its logs may be overwritten by the next launch.
// Safe mode covers the DLSS-G backend's options only, so XeMFG does not offer it.
template<class Report> void SessionNotice(Report report,bool safeModeApplies=true) {
  if(!support::g_previous_unclean.load(std::memory_order_relaxed)) return;
  const uint32_t streak=support::g_unclean_streak.load(std::memory_order_relaxed);
  const bool offerSafe=safeModeApplies && streak>=support::kSafeModeOffer;
  ProblemCard card("##previous_session",offerSafe?T(Str::kTheGameMayHaveClosed_2f77)
                                                 :T(Str::kTheLastSessionMayHave_8e69),Warning);
  ImGui::TextWrapped(T(Str::kIfTheGameCrashedSave_aa60));
  if(offerSafe) ImGui::TextWrapped(T(Str::kUSessionsInARow_c7e5),streak);
  ButtonRow actions(offerSafe?3:2);
  if(actions(T(Str::kSaveSupportFiles_u28),T(Str::kSaveSupportHelp_u29))) SaveSupportFiles(report());
  if(offerSafe && actions(T(Str::kSafeModeNextStart_8548),T(Str::kYourSettingsAreKeptOnly_ee82))) {
    SupportMessage()=support::RequestSafeMode(backend::Directory())
        ?T(Str::kSafeModeIsSetFor_72f7)
        :T(Str::kCouldNotSetSafeMode_85b8);
  }
  if(actions(T(Str::kDismiss_15f3))) {
    support::g_previous_unclean.store(false,std::memory_order_relaxed);
    support::ResetStreak(backend::Directory());
    SupportMessage().clear();
  }
  SupportResult();
}
// While safe mode is on, every page says so: the options look set but do nothing.
inline void SafeModeNotice() {
  if(!support::g_safe_mode.load(std::memory_order_relaxed)) return;
  ProblemCard card("##safe_mode",T(Str::kSafeMode_691b),Warning);
  ImGui::TextWrapped(T(Str::kThisStartRunsWithoutThe_d4e2));
}
// Version left, repository link right: one footer for both backends.
// 1.8.1: this PC at a glance, on the General page. `sync` is null where it is not known.
inline void SystemCard(const char* sync,bool xmxSelected) {
  // 1.10.0 (panel reformulation): collapsed by default, like the chain and the system check.
  if(!SectionHeader(T(Str::kSystem_84bc),false)) return;
  Card card("##system_card");
  const auto& machine=system::ReadMachine();
  const auto& display=system::g_display;
  const bool scrgb=display.known && system::OutputIsScrgb(display.format);
  Readout("##system_output",T(Str::kDisplayOutput_bcc2),display.known?system::OutputName(display.format,display.windowsHdr):T(Str::kWaitingForTheGame_18de),
      T(Str::kTheFormatTheGameIs_bb8f),display.known?Accent:Muted);
  if(display.known) {
    const std::string resolution=std::to_string(display.width)+"x"+std::to_string(display.height)
        +(display.refreshHz?" @ "+std::to_string(display.refreshHz)+" Hz":"");
    Readout("##system_resolution",T(Str::kResolution_18af),resolution.c_str(),T(Str::kTheGameSOutputAnd_ec20),Accent);
  }
  Readout("##system_gpu","GPU",machine.gpu.c_str(),nullptr,Accent);
  Readout("##system_driver",T(Str::kDriver_52ff),machine.driver.c_str(),nullptr,Accent);
  Readout("##system_windows",T(Str::kWindows_028a),machine.windows.c_str(),nullptr,Accent);
  if(sync) Readout("##system_sync",T(Str::kSync_1bba),sync,nullptr,Accent);
  if(xmxSelected && scrgb) Notice(T(Str::kXmxHasNotBeenTested_6f96));
}
inline constexpr const char* kVersionLine="MFG Unlock | 1.13.0 by mavismmg also known as monet, ayase or woni";
// Rests on the bottom of the panel when the page leaves room; otherwise follows the page.
// 1.10.0 (plan 5.2/5.3): the panel's language. Saved in MFGAdaUnlock.ini under
// [Panel] Language; auto follows ReShade's language, then Windows'.
inline std::filesystem::path LanguageIni() { return backend::Directory()/L"MFGAdaUnlock.ini"; }
inline std::string ReadSavedLanguage() {
  wchar_t value[32]{};
  GetPrivateProfileStringW(L"Panel",L"Language",L"auto",value,32,LanguageIni().c_str());
  char narrow[32]{};
  WideCharToMultiByte(CP_UTF8,0,value,-1,narrow,sizeof(narrow)-1,nullptr,nullptr);
  return narrow;
}
inline bool SaveLanguage(const char* code) {
  wchar_t wide[32]{};
  MultiByteToWideChar(CP_UTF8,0,code,-1,wide,31);
  return WritePrivateProfileStringW(L"Panel",L"Language",wide,LanguageIni().c_str())!=FALSE;
}
inline std::string WindowsLanguage() {
  wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
  if(!LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(),SORT_DEFAULT),name,LOCALE_NAME_MAX_LENGTH,0)) return {};
  char narrow[LOCALE_NAME_MAX_LENGTH]{};
  WideCharToMultiByte(CP_UTF8,0,name,-1,narrow,sizeof(narrow)-1,nullptr,nullptr);
  return narrow;
}
#ifndef MFGUNLOCK_UI_PREVIEW
inline std::string ReShadeLanguage() {
  char value[32]=""; size_t size=sizeof(value);
  return reshade::get_config_value(nullptr,"OVERLAY","Language",value,&size)?std::string(value):std::string();
}
// ReShade builds its fonts after add-ons load, so a font set here at start
// applies in this session; set later, it applies from the next start.
inline bool g_language_font_changed=false;
inline void ApplyLanguageFont(i18n::Language language) {
  char current[MAX_PATH]=""; size_t size=sizeof(current);
  if(!reshade::get_config_value(nullptr,"STYLE","Font",current,&size)) current[0]='\0';
  const char* font=i18n::FontToSet(language,current,support::kPanelFontValue,[](const char* path) {
    return GetFileAttributesA(path)!=INVALID_FILE_ATTRIBUTES;
  });
  if(font==nullptr || _stricmp(font,current)==0) return;
  reshade::set_config_value(nullptr,"STYLE","Font",font);
  g_language_font_changed=true;
  reshade::log::message(reshade::log::level::info,(std::string("mfgunlock: panel language needs ")+font+" as ReShade's font; set.").c_str());
}
// Once, when the addon starts (both backends).
inline void InitLanguage() {
  const auto language=i18n::Resolve(ReadSavedLanguage().c_str(),ReShadeLanguage().c_str(),WindowsLanguage().c_str());
  i18n::Select(language);
  ApplyLanguageFont(language);
}
#endif
// Each panel frame, before any text: the chosen language when the font can
// draw it, otherwise English for this frame (no boxes instead of letters).
inline bool g_language_glyphs_missing=false;
inline void BeginLanguageFrame() {
  const auto selected=i18n::Selected();
  ImFont* font=ImGui::GetFont();
  g_language_glyphs_missing=i18n::NeedsGlyphCheck(selected) && font!=nullptr &&
      !font->IsGlyphInFont(static_cast<ImWchar>(i18n::ProbeGlyph(selected)));
  i18n::UseForThisFrame(g_language_glyphs_missing?i18n::Language::kEnglish:selected);
}
// The selector's name for the current language (in its own language when the font can draw it).
inline const char* LanguageName() {
  const auto& current=i18n::kInfo[static_cast<int>(i18n::Selected())];
  ImFont* font=ImGui::GetFont();
  const bool drawable=!i18n::NeedsGlyphCheck(current.language) || font==nullptr ||
                      font->IsGlyphInFont(static_cast<ImWchar>(i18n::ProbeGlyph(current.language)));
  return drawable?current.name:current.code;
}
// The list, in the combo above or the floating window's footer menu.
// A language's name when the current font can draw it, otherwise its code.
inline const char* LanguageLabel(const i18n::Info& info) {
  ImFont* font=ImGui::GetFont();
  const bool drawable=!i18n::NeedsGlyphCheck(info.language) || font==nullptr ||
                      font->IsGlyphInFont(static_cast<ImWchar>(i18n::ProbeGlyph(info.language)));
  return drawable?info.name:info.code;
}
inline void ChooseLanguage(const i18n::Info& info) {
  if(info.language==i18n::Selected()) return;
  i18n::Select(info.language);
  SaveLanguage(info.code);
#ifndef MFGUNLOCK_UI_PREVIEW
  ApplyLanguageFont(info.language);
#endif
}
inline void LanguageItems() {
  const auto selected=i18n::Selected();
  for(const auto& info:i18n::kInfo) {
    std::string label=LanguageLabel(info);
    if(info.machine_translated) label+=" *";
    if(ImGui::Selectable(label.c_str(),info.language==selected)) ChooseLanguage(info);
  }
}
// Its tooltip, for the item just drawn.
inline void LanguageTooltip() {
  if(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && ImGui::BeginTooltip()) {
    ImGui::PushTextWrapPos(ImGui::GetFontSize()*34.f);
    if(i18n::Selected()==i18n::Language::kEnglish) ImGui::TextUnformatted(T(Str::kLanguageLabel_lng));
    else {
      // "Language" stays in English next to the translation, for whoever needs to switch back.
      constexpr const char* kEnglishName=" (Language)";
      ImGui::Text("%s%s",T(Str::kLanguageLabel_lng),kEnglishName);
    }
    ImGui::TextUnformatted(T(Str::kLanguageOfThisPanel_lang));
    ImGui::PopTextWrapPos(); ImGui::EndTooltip();
  }
}
// The selector, in the footer of both panels.
// The names are each in their own language: only drawable ones are listed
// when the font lacks CJK glyphs, so the list never shows boxes.
inline void LanguageSelector() {
  // 1.10.0: no label beside it; the tooltip names it in English too, so a player who picked a
  // language by mistake still finds it.
  ImGui::SetNextItemWidth(ImGui::GetFontSize()*12.5f);
  if(ImGui::BeginCombo("##panel_language",LanguageName())) {
    LanguageItems();
    ImGui::EndCombo();
  }
  LanguageTooltip();
  // Shown in English: this note appears exactly when the font cannot draw the
  // chosen language, and T() then answers in English anyway.
  if(g_language_glyphs_missing) {
    ImGui::SameLine();
    ImGui::TextDisabled("%s",T(Str::kRestartTheGameToLoadFont_lang));
  }
}
// 1.10.0 (panel reformulation): the add-on at the left (name and version, the author below,
// smaller), its actions at the right (language, GitHub), one hint line under both.
#if defined(MFGUNLOCK_BUILD_LABEL)  // a tester build (xemfg/CMakeLists.txt)
inline constexpr const char* kVersion=MFGUNLOCK_BUILD_LABEL;
#else
inline constexpr const char* kVersion="1.13.0";
#endif
inline constexpr const char* kAuthorLine="by mavismmg \xc2\xb7 monet \xc2\xb7 ayase \xc2\xb7 woni";
inline void Footer(const char* /*note: one hint line now covers restarts*/=nullptr) {
  if(FloatingStyle()) return;  // the floating window has its own footer (panel_window.inl)
  const auto& style=ImGui::GetStyle();
  const float line=ImGui::GetTextLineHeightWithSpacing(),buttonRow=ImGui::GetFrameHeightWithSpacing();
  const float github=ImGui::CalcTextSize("GitHub").x+style.FramePadding.x*2.f;
  const float actions=ImGui::GetFontSize()*12.5f+style.ItemSpacing.x+github;
  const float width=ImGui::GetContentRegionAvail().x;
  // The language and GitHub sit beside the name and author line only when both fit; otherwise below them.
  const float block=(std::max)(ImGui::CalcTextSize(kName).x+style.ItemSpacing.x+ImGui::CalcTextSize(kVersion).x,
                               ImGui::CalcTextSize(kAuthorLine).x);
  const bool beside=width>actions+block+ImGui::GetFontSize()*2.f;
  // The hint's height as StatusChip draws it (it wraps in a narrow panel).
  const float pad=6.f*Scale(),chipText=pad*3.f+ImGui::GetFontSize()*.42f;
  const float chip=pad*2.f+ImGui::CalcTextSize(T(Str::kFooterHint_p12),nullptr,false,(std::max)(1.f,width-chipText-pad)).y;
  const float height=style.ItemSpacing.y*5.f+line*2.f+(beside?0.f:buttonRow)+chip+4.f*Scale();
  const float spare=ImGui::GetContentRegionAvail().y-height;
  if(spare>0.f) ImGui::SetCursorPosY(ImGui::GetCursorPosY()+spare);
  ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();
  const float right=ImGui::GetCursorPosX()+ImGui::GetContentRegionAvail().x;
  const float top=ImGui::GetCursorPosY();
  ImGui::BeginGroup();
  ImGui::TextUnformatted(kName); ImGui::SameLine(); ImGui::TextColored(Muted,"%s",kVersion);
  ImGui::TextColored(Muted,"%s",kAuthorLine);
  ImGui::EndGroup();
  const float blockBottom=ImGui::GetCursorPosY();
  if(beside) {
    ImGui::SetCursorPos(ImVec2(right-actions,top+(blockBottom-top-ImGui::GetFrameHeight()-style.ItemSpacing.y)*.5f));
  }
  LanguageSelector();
  ImGui::SameLine();
  static bool failed{};
  if(ImGui::Button("GitHub")) {
    failed=reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",
        L"https://github.com/mavismmg/MFGAdaUnlock-RenoDx",nullptr,nullptr,SW_SHOWNORMAL))<=32;
  }
  Tooltip(T(Str::kOpenTheMaintainedMfgadaunlockRepository_71c5));
  ImGui::SetCursorPosY((std::max)(ImGui::GetCursorPosY(),blockBottom));
  if(failed) Notice(T(Str::kCouldNotOpenTheBrowser_1362));
  StatusChip(T(Str::kFooterHint_p12),Muted);
}
}
