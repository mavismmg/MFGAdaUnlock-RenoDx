// SPDX-License-Identifier: MIT
// 1.12.2 (item 4, stage 3): the standalone card, at the top of the Diagnostics page, shown only when MFG
// Unlock runs in the standalone (its core exports MFGUnlockCoreVersion). The approved design is the
// "Standalone install card" board (Install.dc.html): the file name the game loads, the other names and
// who holds them, a move to a free name or an uninstall at the next start, each with Undo. The file
// work is standalone_install.hpp. Included by addon.cpp before the panel; not a standalone file.
#ifndef MFGUNLOCK_ADDON_FRAGMENTS
#error "standalone_card.inl is included only by addon.cpp"
#endif

namespace standalonecard {
namespace inst = mfgunlock::standalone;
namespace ui = mfgunlock::ui;

// The standalone's DLL: the module MFG Unlock registered with, when it is the standalone's core. Its
// path is the one it was loaded from, also after a move or an uninstall renamed the file.
inline const std::filesystem::path& CorePath() {
  static const std::filesystem::path path = [] {
    const HMODULE core = reshade::internal::get_reshade_module_handle();
    if (!inst::IsCoreModule(core)) return std::filesystem::path{};
    wchar_t buffer[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(core, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return std::filesystem::path{};
    std::filesystem::path file(buffer);
    // The loader keeps the game's import spelling (WINMM.dll): shown, logged and renamed as kNames has it.
    const int index = inst::NameIndex(file);
    if (index >= 0) file.replace_filename(inst::kNames[index]);
    return file;
  }();
  return path;
}
inline bool Active() { return !CorePath().empty(); }

// The design's tones: dot or text colour, fill, rim.
enum class Tone { kGreen, kAmber, kBlue, kRed, kGrey };
inline ImVec4 ToneColor(Tone tone) {
  switch (tone) {
    case Tone::kGreen: return ImVec4(.435f, .890f, .706f, 1.f);  // #6fe3b4
    case Tone::kAmber: return ImVec4(1.f, .788f, .420f, 1.f);    // #ffc96b
    case Tone::kBlue: return ImVec4(.561f, .714f, .933f, 1.f);   // #8fb6ee
    case Tone::kRed: return ImVec4(1.f, .541f, .541f, 1.f);      // #ff8a8a
    default: return ui::FloatingMuted;
  }
}
inline ImVec4 ToneText(Tone tone) {
  switch (tone) {
    case Tone::kGreen: return ImVec4(.788f, .961f, .890f, 1.f);
    case Tone::kAmber: return ImVec4(1.f, .886f, .678f, 1.f);
    case Tone::kBlue: return ImVec4(.827f, .886f, .973f, 1.f);
    case Tone::kRed: return ImVec4(1.f, .816f, .816f, 1.f);
    default: return ImVec4(.788f, .827f, .878f, 1.f);
  }
}
inline ImVec4 WithAlpha(ImVec4 color, float alpha) { return ImVec4(color.x, color.y, color.z, alpha); }

// UTF-8 text of a path (C++20's u8string is char8_t).
inline std::string Utf8(const std::filesystem::path& path) {
  const auto text = path.u8string();
  return std::string(text.begin(), text.end());
}

inline std::string Fill(std::string text, std::initializer_list<std::pair<const char*, std::string>> values) {
  for (const auto& [key, value] : values) {
    const std::string token = std::string("{") + key + "}";
    for (size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + value.size()))
      text.replace(at, token.size(), value);
  }
  return text;
}
inline std::string Name(int index) {
  return index >= 0 && index < inst::kNameCount ? Utf8(inst::kNames[index]) : std::string();
}

struct State {
  inst::Status status;
  uint64_t read_ms = 0;
  int pick = -1;
  bool confirm = false;
  std::string error;
};
inline State& Ui() {
  static State state;
  return state;
}
inline void Refresh(bool force) {
  State& state = Ui();
  const uint64_t now = GetTickCount64();
  if (!force && state.read_ms != 0 && now - state.read_ms < 3000) return;
  state.status = inst::Read(CorePath());
  state.read_ms = now;
  if (state.pick < 0) state.pick = state.status.current >= 0 ? state.status.current : 0;
}
inline void Done(inst::Result result, DWORD error) {
  State& state = Ui();
  state.confirm = false;
  state.error = result == inst::Result::kOk ? std::string()
                                            : Fill(T(Str::kStandaloneFailed_s12), {{"error", std::to_string(error)}});
  Refresh(true);
  reshade::log::message(result == inst::Result::kOk ? reshade::log::level::info : reshade::log::level::warning,
                        ("mfgunlock: standalone card: " + std::string(result == inst::Result::kOk ? "done" : "failed, error " + std::to_string(error)) +
                         "; phase " + std::to_string(static_cast<int>(state.status.phase)) + ", next " + Name(state.status.next) + ".")
                            .c_str());
}

// A small tinted chip whose right edge is at `right`, centred on `center_y`.
inline void Chip(ImDrawList* draw, float right, float center_y, const char* text, Tone tone) {
  ui::TextSize size(11.f);
  const ImVec2 text_size = ImGui::CalcTextSize(text);
  const float pad_x = ui::Px(8.f), pad_y = ui::Px(2.f);
  const ImVec2 a(right - text_size.x - pad_x * 2.f, center_y - text_size.y * .5f - pad_y), b(right, center_y + text_size.y * .5f + pad_y);
  const ImVec4 color = ToneColor(tone);
  draw->AddRectFilled(a, b, ImGui::GetColorU32(WithAlpha(color, tone == Tone::kGrey ? .06f : .10f)), ui::Px(6.f));
  draw->AddRect(a, b, ImGui::GetColorU32(WithAlpha(color, tone == Tone::kGrey ? .14f : .40f)), ui::Px(6.f), 0, ui::BorderWidth() * .7f);
  draw->AddText(ImVec2(a.x + pad_x, a.y + pad_y), ImGui::GetColorU32(ToneText(tone)), text);
}

// One name of the list: a radio, the file name, who holds it. Returns true when clicked.
inline bool NameRow(int index, const char* chip, Tone tone, bool selected, bool dim, bool enabled) {
  const float width = ImGui::GetContentRegionAvail().x, height = ui::Px(32.f);
  const ImVec2 at = ImGui::GetCursorScreenPos();
  ImGui::PushID(index);
  ImGui::BeginDisabled(!enabled);
  const bool clicked = ImGui::InvisibleButton("##name", ImVec2(width, height));
  ImGui::EndDisabled();
  const bool hovered = enabled && ImGui::IsItemHovered();
  ImGui::PopID();
  auto* draw = ImGui::GetWindowDrawList();
  const ImVec2 end(at.x + width, at.y + height);
  const float corner = ui::Px(8.f);
  draw->AddRectFilled(at, end, ImGui::GetColorU32(selected ? ImVec4(.173f, .365f, .62f, .22f) : ui::Glass(1.f, hovered ? .07f : .03f)), corner);
  draw->AddRect(at, end, ImGui::GetColorU32(selected ? ImVec4(.43f, .59f, .82f, .45f) : ui::Glass(1.f, .08f)), corner, 0, ui::BorderWidth() * .7f);
  const float center_y = at.y + height * .5f, radio_x = at.x + ui::Px(10.f) + ui::Px(7.f);
  const ImVec4 radio = selected ? ToneColor(Tone::kBlue) : ui::Glass(1.f, .35f);
  draw->AddCircle(ImVec2(radio_x, center_y), ui::Px(6.25f), ImGui::GetColorU32(radio), 0, ui::Px(1.5f));
  if (selected) draw->AddCircleFilled(ImVec2(radio_x, center_y), ui::Px(3.f), ImGui::GetColorU32(radio));
  {
    ui::TextSize size(13.f);
    const std::string name = Name(index);
    const float text_h = ImGui::GetTextLineHeight();
    draw->AddText(ImVec2(radio_x + ui::Px(7.f) + ui::Px(10.f), center_y - text_h * .5f),
                  ImGui::GetColorU32(dim ? ui::FloatingMuted : ui::Bright), name.c_str());
  }
  Chip(draw, end.x - ui::Px(10.f), center_y, chip, tone);
  return clicked;
}

// A note: a tinted box with a dot, the text wrapped beside it.
inline void Note(const std::string& text, Tone tone) {
  ui::TextSize size(12.f);
  const float width = ImGui::GetContentRegionAvail().x, pad_x = ui::Px(10.f), pad_y = ui::Px(8.f), dot = ui::Px(7.f);
  const float text_x = pad_x + dot + ui::Px(8.f), wrap = (std::max)(1.f, width - text_x - pad_x);
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const float bottom = at.y + pad_y * 2.f + ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap).y;
  auto* draw = ImGui::GetWindowDrawList();
  const ImVec4 color = ToneColor(tone);
  draw->AddRectFilled(at, ImVec2(at.x + width, bottom), ImGui::GetColorU32(WithAlpha(color, .10f)), ui::Px(8.f));
  draw->AddRect(at, ImVec2(at.x + width, bottom), ImGui::GetColorU32(WithAlpha(color, .40f)), ui::Px(8.f), 0, ui::BorderWidth() * .7f);
  draw->AddCircleFilled(ImVec2(at.x + pad_x + dot * .5f, at.y + pad_y + ImGui::GetTextLineHeight() * .5f), dot * .5f, ImGui::GetColorU32(color));
  ImGui::SetCursorScreenPos(ImVec2(at.x + text_x, at.y + pad_y));
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
  ImGui::PushStyleColor(ImGuiCol_Text, ToneText(tone));
  ImGui::TextUnformatted(text.c_str());
  ImGui::PopStyleColor();
  ImGui::PopTextWrapPos();
  ImGui::SetCursorScreenPos(ImVec2(at.x, bottom));
  ImGui::Dummy(ImVec2(width, 0.f));
}

enum class ButtonKind { kPrimary, kSecondary, kDanger, kDangerPrimary };
inline bool Button(const char* label, ButtonKind kind, bool enabled = true) {
  ImVec4 fill = ui::RaisedFill(), hover = ui::HoverFill(), text = ui::Bright, border = ui::Glass(1.f, .14f);
  if (kind == ButtonKind::kPrimary) fill = ui::AccentFill(), hover = ImVec4(.23f, .44f, .72f, .95f), border = ImVec4(0, 0, 0, 0);
  if (kind == ButtonKind::kDangerPrimary) fill = ImVec4(.71f, .28f, .28f, 1.f), hover = ImVec4(.80f, .33f, .33f, 1.f), border = ImVec4(0, 0, 0, 0);
  if (kind == ButtonKind::kDanger) text = ImVec4(1.f, .70f, .70f, 1.f), border = ImVec4(1.f, .47f, .47f, .45f);
  ImGui::PushStyleColor(ImGuiCol_Button, fill);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, hover);
  ImGui::PushStyleColor(ImGuiCol_Text, text);
  ImGui::PushStyleColor(ImGuiCol_Border, border);
  ImGui::BeginDisabled(!enabled);
  bool pressed;
  {
    ui::Semibold weight(kind == ButtonKind::kPrimary || kind == ButtonKind::kDangerPrimary);
    pressed = ImGui::Button(label);
  }
  ImGui::EndDisabled();
  ImGui::PopStyleColor(5);
  return pressed && enabled;
}

inline void DrawCard() {
  if (!Active()) return;
  Refresh(false);
  State& state = Ui();
  const inst::Status& status = state.status;
  const std::filesystem::path& self = CorePath();
  const std::string current = Utf8(self.filename());

  ui::Card card("##standalone_card");
  if (!card) return;

  // Title and its state, at the right.
  const bool installed = status.phase == inst::Phase::kInstalled;
  const Tone pill_tone = installed ? Tone::kGreen : Tone::kAmber;
  const char* pill = installed ? T(Str::kStandaloneRunning_s12) : T(Str::kStandaloneRestartGame_s12);
  {
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    { ui::TextSize size(14.f, true); ImGui::TextUnformatted(T(Str::kStandaloneTitle_s12)); }
    ui::TextSize size(12.f);
    const float dot = ui::Px(7.f), gap = ui::Px(6.f), width = dot + gap + ImGui::CalcTextSize(pill).x;
    ImGui::SameLine(right - width);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + dot * .5f, at.y + ImGui::GetTextLineHeight() * .5f + ui::Px(2.f)), dot * .5f,
                                                ImGui::GetColorU32(ToneColor(pill_tone)));
    ImGui::SetCursorScreenPos(ImVec2(at.x + dot + gap, at.y + ui::Px(2.f)));
    ImGui::TextColored(ToneColor(pill_tone), "%s", pill);
  }
  ui::Description(T(Str::kStandaloneIntro_s12));

  // Where it is: measured first, then the well, then its text.
  {
    const float width = ImGui::GetContentRegionAvail().x, pad = ui::Px(10.f), gap = ui::Px(4.f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const std::string folder = Utf8(self.parent_path());
    float line = 0.f, folder_h = 0.f;
    { ui::TextSize size(13.f); line = ImGui::GetTextLineHeight(); }
    { ui::TextSize size(12.f); folder_h = ImGui::CalcTextSize(folder.c_str(), nullptr, false, width - pad * 2.f).y; }
    const float bottom = at.y + pad * 2.f + line + gap + folder_h;
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + width, bottom), ImGui::GetColorU32(ui::Glass(0.f, .22f)), ui::Px(10.f));
    draw->AddRect(at, ImVec2(at.x + width, bottom), ImGui::GetColorU32(ui::Glass(1.f, .08f)), ui::Px(10.f), 0, ui::BorderWidth() * .7f);
    {
      ui::TextSize size(13.f);
      ImGui::SetCursorScreenPos(ImVec2(at.x + pad, at.y + pad));
      ImGui::TextUnformatted(T(Str::kStandaloneInstalledAs_s12));
      ui::Semibold weight;
      ImGui::SetCursorScreenPos(ImVec2(at.x + width - pad - ImGui::CalcTextSize(current.c_str()).x, at.y + pad));
      ImGui::TextUnformatted(current.c_str());
    }
    {
      ui::TextSize size(12.f);
      ImGui::SetCursorScreenPos(ImVec2(at.x + pad, at.y + pad + line + gap));
      ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - pad * 2.f);
      ImGui::TextColored(ui::FloatingMuted, "%s", folder.c_str());
      ImGui::PopTextWrapPos();
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x, bottom));
    ImGui::Dummy(ImVec2(width, 0.f));
  }

  if (!status.anticheat.empty())
    Note(Fill(T(Str::kStandaloneAntiCheat_s12), {{"anticheat", status.anticheat}}), Tone::kAmber);

  { ui::TextSize size(13.f, true); ImGui::TextUnformatted(T(Str::kStandaloneFileName_s12)); }
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + ui::Px(2.f));
  ui::Description(T(Str::kStandaloneFileNameHelp_s12));

  // The names, and who holds each.
  const int shown = installed ? state.pick : status.phase == inst::Phase::kMoving ? status.next : status.current;
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, ui::Px(4.f)));
  for (int i = 0; i < inst::kNameCount; ++i) {
    const char* chip = T(Str::kStandaloneFree_s12);
    Tone tone = Tone::kGrey;
    switch (status.owners[i]) {
      case inst::Owner::kThis: chip = T(Str::kStandaloneThisFile_s12), tone = Tone::kBlue; break;
      case inst::Owner::kStandalone:
        if (status.phase == inst::Phase::kMoving && i == status.next) chip = T(Str::kStandaloneNextStart_s12), tone = Tone::kGreen;
        else chip = T(Str::kStandaloneCopy_s12), tone = Tone::kAmber;
        break;
      case inst::Owner::kReShade: chip = T(Str::kStandaloneReShade_s12), tone = Tone::kAmber; break;
      case inst::Owner::kOther: chip = T(Str::kStandaloneAnotherMod_s12), tone = Tone::kAmber; break;
      default:
        if (!installed && i == status.current) chip = T(Str::kStandaloneUntilRestart_s12);
        break;
    }
    const bool taken = tone == Tone::kAmber;
    if (NameRow(i, chip, tone, i == shown, taken, installed && !state.confirm)) {
      state.pick = i;
      state.error.clear();
    }
  }
  ImGui::PopStyleVar();

  // What the choice means.
  const std::string picked = Name(state.pick);
  if (status.phase == inst::Phase::kMoving) {
    Note(Fill(T(Str::kStandaloneMovedNote_s12), {{"new", Name(status.next)}, {"old", current}}), Tone::kGreen);
  } else if (status.phase == inst::Phase::kRemoving) {
    Note(Fill(T(Str::kStandaloneRemovedNote_s12), {{"old", current}}), Tone::kRed);
  } else if (state.confirm) {
    Note(Fill(T(Str::kStandaloneUninstallNote_s12), {{"old", current}}), Tone::kRed);
  } else if (state.pick >= 0 && state.pick != status.current) {
    switch (status.owners[state.pick]) {
      case inst::Owner::kFree: Note(Fill(T(Str::kStandaloneMoveNote_s12), {{"new", picked}, {"old", current}}), Tone::kBlue); break;
      case inst::Owner::kReShade: Note(Fill(T(Str::kStandaloneTakenReShade_s12), {{"new", picked}}), Tone::kAmber); break;
      case inst::Owner::kStandalone: Note(Fill(T(Str::kStandaloneTakenCopy_s12), {{"new", picked}}), Tone::kAmber); break;
      default: Note(Fill(T(Str::kStandaloneTakenMod_s12), {{"new", picked}}), Tone::kAmber); break;
    }
  }
  if (!state.error.empty()) Note(state.error, Tone::kRed);

  // The actions; the folder at the right.
  {
    ui::TextSize size(13.f);
    const float row_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;  // GetWindowContentRegionMax is not in ReShade's table
    DWORD error = 0;
    if (status.phase == inst::Phase::kMoving) {
      if (Button(T(Str::kStandaloneUndo_s12), ButtonKind::kSecondary)) Done(inst::UndoMove(self, status.next, &error), error);
    } else if (status.phase == inst::Phase::kRemoving) {
      if (Button(T(Str::kStandaloneUndo_s12), ButtonKind::kSecondary)) Done(inst::UndoUninstall(self, &error), error);
    } else if (state.confirm) {
      if (Button(T(Str::kStandaloneCancel_s12), ButtonKind::kSecondary)) state.confirm = false;
      ImGui::SameLine(0.f, ui::Px(8.f));
      if (Button(T(Str::kStandaloneUninstall_s12), ButtonKind::kDangerPrimary)) Done(inst::Uninstall(self, &error), error);
    } else {
      const bool same = state.pick == status.current || state.pick < 0;
      const bool free = !same && status.owners[state.pick] == inst::Owner::kFree;
      const std::string label = same ? Fill(T(Str::kStandaloneKeep_s12), {{"old", current}}) : Fill(T(Str::kStandaloneUse_s12), {{"new", picked}});
      if (Button(label.c_str(), ButtonKind::kPrimary, free)) Done(inst::Move(self, state.pick, &error), error);
      ImGui::SameLine(0.f, ui::Px(8.f));
      if (Button(T(Str::kStandaloneUninstallAsk_s12), ButtonKind::kDanger)) {
        state.confirm = true;
        state.error.clear();
      }
    }
    const char* open = T(Str::kStandaloneOpenFolder_s12);
    ImGui::SameLine(row_right - ImGui::CalcTextSize(open).x - ImGui::GetStyle().FramePadding.x * 2.f);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ui::Glass(1.f, .06f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ui::Glass(1.f, .10f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.663f, .769f, .918f, 1.f));  // #a9c4ea
    if (ImGui::Button(open)) ShellExecuteW(nullptr, L"open", self.parent_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    ImGui::PopStyleColor(5);
  }
}

// At start, in the standalone: the file an earlier move set aside goes (<name>.mfgunlock-old). Off the
// loader lock, on a thread of its own.
inline void Startup() {
  if (!Active()) return;
  std::thread([] {
    const auto folder = CorePath().parent_path();
    const int deleted = inst::CleanupOld(folder);
    reshade::log::message(reshade::log::level::info,
                          ("mfgunlock: running in the standalone, loaded as " + Utf8(CorePath().filename()) +
                           (deleted > 0 ? "; removed the file an earlier move set aside." : "."))
                              .c_str());
  }).detach();
}
}  // namespace standalonecard
