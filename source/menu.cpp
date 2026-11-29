#include "romarchive.h"
#include "menu.h"
#include "config.h"
#include "core_host.h"
#include "covers.h"
#include "net.h"
#include "input.h"
#include "log.h"
#include "paths.h"
#include "video.h"
#include "imgui.h"
#include "perf.h"
#include "stb_image.h"
#include <switch.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <sys/stat.h>

// Iconos de botones de la fuente NintendoExt del sistema
#define G_A  ""
#define G_B  ""
#define G_X  ""
#define G_Y  ""
#define G_L  ""
#define G_R  ""
#define G_ZL ""
#define G_ZR ""
#define G_PLUS  ""
#define G_MINUS ""

// Paleta
// Paleta del diseño: azul medianoche, superficies apenas más claras y un único acento azul
static const ImVec4 C_BG      = ImVec4(0.039f, 0.059f, 0.118f, 0.97f);   // #0A0F1E
static const ImVec4 C_PANEL   = ImVec4(0.071f, 0.102f, 0.180f, 1.00f);   // #121A2E
static const ImVec4 C_PANEL2  = ImVec4(0.102f, 0.141f, 0.251f, 1.00f);   // #1A2440
static const ImVec4 C_LINE    = ImVec4(0.110f, 0.149f, 0.251f, 1.00f);   // #1C2640
static const ImVec4 C_ACCENT  = ImVec4(0.298f, 0.510f, 1.000f, 1.00f);   // #4C82FF
static const ImVec4 C_ACCENT2 = ImVec4(0.561f, 0.690f, 1.000f, 1.00f);   // #8FB0FF
static const ImVec4 C_TEXT    = ImVec4(0.910f, 0.925f, 0.965f, 1.00f);   // #E8ECF6
static const ImVec4 C_MUTED   = ImVec4(0.576f, 0.627f, 0.741f, 1.00f);   // #93A0BD
static const ImVec4 C_DANGER  = ImVec4(0.922f, 0.341f, 0.341f, 1.00f);
static const ImVec4 C_WARN    = ImVec4(1.000f, 0.690f, 0.290f, 1.00f);

static u64 s_lastTick = 0;
static float easeOut(float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return 1.f - (1.f - t) * (1.f - t) * (1.f - t); }
static ImU32 col(ImVec4 c, float a = 1.f) { c.w *= a; return ImGui::GetColorU32(c); }

// ------------------------------------------------------------------ init
bool Menu::init() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.ConfigNavCursorVisibleAlways = false;   // sin recuadro: el foco se ve con el color del elemento
    io.KeyRepeatDelay = 0.28f;      // desplazamiento fluido al mantener la cruceta
    io.KeyRepeatRate = 0.065f;

    scale_ = video_.screenH() / 1080.f;
    // Más pequeña que antes (34 -> 25 px a 1080p): cabe más sin tapar nada y sigue legible en portátil
    float body = std::round(23.f * scale_) + 2.f, title = std::round(body * 1.32f), small = std::round(body * 0.84f);
    static const ImWchar extRange[] = {0xE000, 0xE152, 0};
    // Latín + símbolos que usa la interfaz (◀ ▶ ★)
    static ImVector<ImWchar> ranges;
    if (ranges.empty()) {
        ImFontGlyphRangesBuilder b;
        b.AddRanges(io.Fonts->GetGlyphRangesDefault());
        b.AddText("\u25C0\u25B6\u2605\u2026\u2192\u25CF");
        b.BuildRanges(&ranges);
    }
    PlFontData std_, ext;
    bool havePl = R_SUCCEEDED(plInitialize(PlServiceType_User)) &&
                  R_SUCCEEDED(plGetSharedFontByType(&std_, PlSharedFontType_Standard));
    auto addFont = [&](float px) -> ImFont* {
        ImFontConfig cfg; cfg.FontDataOwnedByAtlas = false; cfg.OversampleH = 2;
        ImFont* f = havePl ? io.Fonts->AddFontFromMemoryTTF(std_.address, std_.size, px, &cfg, ranges.Data)
                           : io.Fonts->AddFontDefault();
        // Iconos de botones (A, B, L, R...) mezclados en la misma fuente
        if (havePl && R_SUCCEEDED(plGetSharedFontByType(&ext, PlSharedFontType_NintendoExt))) {
            ImFontConfig e; e.FontDataOwnedByAtlas = false; e.MergeMode = true; e.GlyphOffset.y = px * 0.08f;
            io.Fonts->AddFontFromMemoryTTF(ext.address, ext.size, px, &e, extRange);
        }
        return f;
    };
    fontBody_ = addFont(body);
    fontTitle_ = addFont(title);
    fontSmall_ = addFont(small);
    psmInitialize();
    applyStyle();
    return video_.imguiInit();
}

void Menu::applyStyle() {
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowPadding = ImVec2(0, 0);
    st.FramePadding = ImVec2(18, 11);
    st.ItemSpacing = ImVec2(14, 12);
    st.ItemInnerSpacing = ImVec2(8, 6);
    st.ScrollbarSize = 10;
    st.WindowRounding = 0; st.ChildRounding = 12; st.FrameRounding = 10; st.PopupRounding = 16;
    st.GrabRounding = 10; st.ScrollbarRounding = 10;
    st.WindowBorderSize = 0; st.ChildBorderSize = 0; st.PopupBorderSize = 0; st.FrameBorderSize = 0;
    st.SelectableTextAlign = ImVec2(0, 0.5f);
    st.ScaleAllSizes(scale_);
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = C_TEXT;                 c[ImGuiCol_TextDisabled] = C_MUTED;
    c[ImGuiCol_WindowBg] = C_BG;               c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = C_PANEL;            c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
    c[ImGuiCol_FrameBg] = C_PANEL2;            c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.19f, 0.32f, 1);
    c[ImGuiCol_Button] = C_PANEL2;             c[ImGuiCol_ButtonHovered] = ImVec4(0.14f, 0.19f, 0.32f, 1);
    c[ImGuiCol_ButtonActive] = C_ACCENT;
    c[ImGuiCol_Header] = ImVec4(C_ACCENT.x, C_ACCENT.y, C_ACCENT.z, 0.30f);
    c[ImGuiCol_HeaderHovered] = ImVec4(C_ACCENT.x, C_ACCENT.y, C_ACCENT.z, 0.40f);
    c[ImGuiCol_HeaderActive] = ImVec4(C_ACCENT.x, C_ACCENT.y, C_ACCENT.z, 0.60f);
    c[ImGuiCol_NavCursor] = ImVec4(0, 0, 0, 0);   // sin recuadro azul/verde
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.15f);
    c[ImGuiCol_Separator] = C_LINE;
    c[ImGuiCol_CheckMark] = C_ACCENT2;
}

void Menu::shutdown() {
    video_.imguiShutdown();
    ImGui::DestroyContext();
    psmExit();
    plExit();
}

void Menu::onGameLoaded(const std::string& rom) {
    error_.clear(); open = false; tab_ = 1;
    toast("Cargado: " + paths::stem(rom));
}

void Menu::toast(const std::string& msg) {
    toast_ = msg;
    toastStart_ = armGetSystemTick();
    toastUntil_ = toastStart_ + armNsToTicks(2800000000ULL);
}

// Lo que antes se consultaba cada frame (stat() en la microSD, IPC de batería) ahora se refresca
// solo cada cierto tiempo o cuando cambia algo: eran la causa de los tirones del menú.
void Menu::refreshStatus(bool force) {
    u64 now = armGetSystemTick();
    if (force || armTicksToNs(now - lastStatus_) > 3000000000ULL) {
        lastStatus_ = now;
        biosMissing_ = !paths::missingBios().empty();
        for (int i = 0; i < 10; i++) stateExists_[i] = core_.loaded() && core_.stateExists(i);
        bool on = net::online();
        if (on && !wasOnline_) covers::retryMissing();
        wasOnline_ = on;
    }
    if (force || armTicksToNs(now - lastBattery_) > 30000000000ULL || !lastBattery_) {
        lastBattery_ = now;
        u32 b = 0; if (R_SUCCEEDED(psmGetBatteryChargePercentage(&b))) battery_ = b;
    }
    time_t t = time(nullptr);
    strftime(clock_, sizeof clock_, "%H:%M", localtime(&t));
}

// ------------------------------------------------------------------ entrada del mando -> ImGui
void Menu::feedInput() {
    ImGuiIO& io = ImGui::GetIO();
    u64 now = armGetSystemTick();
    io.DeltaTime = s_lastTick ? (float)(armTicksToNs(now - s_lastTick) / 1e9) : 1.f / 60.f;
    if (io.DeltaTime <= 0 || io.DeltaTime > 0.25f) io.DeltaTime = 1.f / 60.f;
    s_lastTick = now;
    io.DisplaySize = ImVec2((float)video_.screenW(), (float)video_.screenH());

    u64 h = input_.held();
    auto key = [&](ImGuiKey k, u64 mask) { io.AddKeyEvent(k, (h & mask) != 0); };
    key(ImGuiKey_GamepadDpadUp, HidNpadButton_Up | HidNpadButton_StickLUp);
    key(ImGuiKey_GamepadDpadDown, HidNpadButton_Down | HidNpadButton_StickLDown);
    key(ImGuiKey_GamepadDpadLeft, HidNpadButton_Left | HidNpadButton_StickLLeft);
    key(ImGuiKey_GamepadDpadRight, HidNpadButton_Right | HidNpadButton_StickLRight);
    key(ImGuiKey_GamepadFaceDown, HidNpadButton_A);    // aceptar (convención Nintendo)
    key(ImGuiKey_GamepadFaceRight, HidNpadButton_B);   // volver
    key(ImGuiKey_GamepadFaceUp, HidNpadButton_X);

    // Táctil: un toque es un clic; si el dedo se mueve más de 14 px es un arrastre (desplaza la lista
    // y NO pulsa nada); mantener 0,6 s sin moverse abre las opciones del juego.
    HidTouchScreenState ts = {};
    bool down = hidGetTouchScreenStates(&ts, 1) && ts.count > 0;
    float tx = down ? ts.touches[0].x * io.DisplaySize.x / 1280.f : touchX_;
    float ty = down ? ts.touches[0].y * io.DisplaySize.y / 720.f : touchY_;
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    if (down && !touchDown_) {                       // empieza el toque
        startX_ = tx; startY_ = ty; touchDragging_ = false; holdTime_ = 0; longFired_ = false; cancelClick_ = false;
        scrollVel_ = 0; scrollClaim_ = nextClaim_ = 0;
    }
    dragDY_ = down && touchDown_ ? ty - touchY_ : 0;
    if (down) {
        holdTime_ += io.DeltaTime;
        if (!touchDragging_ && (fabsf(tx - startX_) > 14 * scale_ || fabsf(ty - startY_) > 14 * scale_)) {
            touchDragging_ = true; cancelClick_ = true;
        }
    }
    touchX_ = tx; touchY_ = ty;
    if (cancelClick_) {
        // Se aparta el puntero antes de soltar: así ImGui no cuenta el arrastre como pulsación
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        io.AddMouseButtonEvent(0, false);
    } else if (down) {
        io.AddMousePosEvent(tx, ty);
        io.AddMouseButtonEvent(0, true);
    } else {
        io.AddMouseButtonEvent(0, false);
        if (touchDown_) io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);   // sin "hover" pegado tras soltar
    }
    if (!down && !touchDown_) { cancelClick_ = false; longFired_ = false; }   // sin toque: estado limpio
    touchDown_ = down;
    // Cualquier pulsación del mando vuelve a mostrar el foco (y lo devuelve al contenido)
    if (input_.down() & (HidNpadButton_AnyUp | HidNpadButton_AnyDown | HidNpadButton_AnyLeft | HidNpadButton_AnyRight |
                         HidNpadButton_A | HidNpadButton_X)) {
        ImGui::SetNavCursorVisible(true);
        if (sidebarFocused_) refocusContent_ = true;
    }

    u64 d = input_.down();
    if (!confirmOpen_ && !gameOptsOpen_ && !keepOpen_) {
        if (d & HidNpadButton_R) wantTab_ = (tab_ + 1) % 4;
        if (d & HidNpadButton_L) wantTab_ = (tab_ + 3) % 4;
    }
}

// ------------------------------------------------------------------ piezas comunes
// Botón grande con color propio
static bool BigButton(const char* label, ImVec4 color, float w, float h) {
    ImGui::PushStyleColor(ImGuiCol_Button, color);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(color.x * 1.15f, color.y * 1.15f, color.z * 1.15f, color.w));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(color.x * 0.85f, color.y * 0.85f, color.z * 0.85f, color.w));
    bool r = ImGui::Button(label, ImVec2(w, h));
    ImGui::PopStyleColor(3);
    return r;
}

// Arrastre con el dedo en la ventana actual. Si hay ventanas anidadas, se queda con la más interna
// que tenga contenido desplazable. Al soltar sigue un poco por inercia.
void Menu::touchScroll() {
    ImGuiIO& io = ImGui::GetIO();
    unsigned id = ImGui::GetID("##touchscroll");
    ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    bool inside = startX_ >= wp.x && startX_ < wp.x + ws.x && startY_ >= wp.y && startY_ < wp.y + ws.y;
    if (touchDragging_ && inside && ImGui::GetScrollMaxY() > 0 && scrollClaim_ == 0) nextClaim_ = id;
    // Stick derecho: desplaza la lista de la sección actual (velocidad proporcional a la inclinación)
    HidAnalogStickState rs = input_.stick(0, 1);
    float ry = rs.y / 32767.f;
    if (fabsf(ry) > 0.18f) {
        float sp = (fabsf(ry) - 0.18f) / 0.82f;
        ImGui::SetScrollY(ImGui::GetScrollY() - (ry > 0 ? 1.f : -1.f) * sp * sp * 2200.f * scale_ * io.DeltaTime);
    }
    if (id != scrollClaim_) return;
    if (touchDown_ && touchDragging_) {
        ImGui::SetScrollY(ImGui::GetScrollY() - dragDY_);
        if (io.DeltaTime > 0) scrollVel_ = scrollVel_ * 0.6f + (-dragDY_ / io.DeltaTime) * 0.4f;
    } else if (fabsf(scrollVel_) > 20.f) {
        ImGui::SetScrollY(ImGui::GetScrollY() + scrollVel_ * io.DeltaTime);
        scrollVel_ *= powf(0.04f, io.DeltaTime);      // frenado suave
    } else {
        scrollVel_ = 0;
    }
}

// Tarjeta (fondo redondeado) alrededor de un bloque
static void BeginCard(const char* id, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, C_PANEL);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22, 18));
    ImGui::BeginChild(id, ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding);
}
static void EndCard() { ImGui::EndChild(); ImGui::PopStyleVar(); ImGui::PopStyleColor(); }

void Menu::drawHeader() {
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    float hh = ImGui::GetFontSize() * 2.3f;
    float W = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(fontTitle_);
    float ty = p0.y + (hh - ImGui::GetFontSize()) * 0.5f;
    dl->AddText(ImVec2(p0.x, ty), col(C_ACCENT), "PSX");
    float lx = p0.x + ImGui::CalcTextSize("PSX").x;
    dl->AddText(ImVec2(lx, ty), col(C_TEXT), "-K2");
    lx += ImGui::CalcTextSize("-K2").x;
    ImGui::PopFont();
    float by = p0.y + (hh - ImGui::GetFontSize()) * 0.5f;
    if (core_.loaded()) {
        std::string g = core_.gameStem();
        dl->AddText(ImVec2(lx + 28 * scale_, by), col(C_MUTED), g.c_str());
    }
    char right[64];
    snprintf(right, sizeof right, "%s%s    %u%%", wasOnline_ ? "\u25CF En línea    " : "", clock_, battery_);
    float rw = ImGui::CalcTextSize(right).x;
    dl->AddText(ImVec2(p0.x + W - rw, by), col(ImVec4(0.79f, 0.82f, 0.90f, 1)), right);
    ImGui::Dummy(ImVec2(W, hh));
}

void Menu::drawSidebar(float w) {
    static const char* kNames[5] = {"Biblioteca", "Juego", "Ajustes", "Información", "Salir"};
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 14 * scale_));
    // Sin navegación por mando: las secciones se cambian con L/R (o tocando)
    ImGui::BeginChild("side", ImVec2(w, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNavInputs | ImGuiWindowFlags_NoNavFocus);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
    dl->AddLine(ImVec2(wp.x + ws.x - 1, wp.y), ImVec2(wp.x + ws.x - 1, wp.y + ws.y), col(C_LINE), 1.5f * scale_);
    float itemH = ImGui::GetFontSize() * 2.15f;
    float iw = w - 18 * scale_;
    for (int i = 0; i < 5; i++) {
        bool exit = i == 4;
        if (exit) ImGui::SetCursorPosY(ImGui::GetWindowHeight() - itemH - 14 * scale_);   // Salir, abajo del todo
        bool sel = tab_ == i;
        bool disabled = (i == 1 && !core_.loaded());
        ImVec2 p = ImGui::GetCursorScreenPos();
        bool hov = ImGui::IsMouseHoveringRect(p, ImVec2(p.x + iw, p.y + itemH));
        float rad = 10 * scale_;
        if (exit) {
            dl->AddRect(p, ImVec2(p.x + iw, p.y + itemH), col(ImVec4(0.23f, 0.14f, 0.19f, 1)), rad, 0, 1.5f * scale_);
            if (hov) dl->AddRectFilled(p, ImVec2(p.x + iw, p.y + itemH), col(ImVec4(0.23f, 0.14f, 0.19f, 0.6f)), rad);
        } else if (sel) {
            dl->AddRectFilled(p, ImVec2(p.x + iw, p.y + itemH), col(C_PANEL2), rad);
            dl->AddRectFilled(p, ImVec2(p.x + 4 * scale_, p.y + itemH), col(C_ACCENT), 2 * scale_);
        } else if (hov && !disabled) {
            dl->AddRectFilled(p, ImVec2(p.x + iw, p.y + itemH), col(C_PANEL), rad);
        }
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("tab", ImVec2(iw, itemH)) && !disabled) {
            if (exit) { confirmOpen_ = true; confirmCat_ = "__salir__"; }
            else wantTab_ = i;
            refocusContent_ = true;
        }
        ImGui::PopID();
        ImVec2 ts = ImGui::CalcTextSize(kNames[i]);
        ImVec4 tc = exit ? ImVec4(1.f, 0.61f, 0.61f, 1) : disabled ? C_MUTED : sel ? C_TEXT : ImVec4(0.72f, 0.76f, 0.85f, 1);
        dl->AddText(ImVec2(p.x + 16 * scale_, p.y + (itemH - ts.y) * 0.5f), col(tc, disabled ? 0.5f : 1.f), kNames[i]);
        ImGui::Dummy(ImVec2(0, 2 * scale_));
    }
    sidebarFocused_ = ImGui::IsWindowFocused();
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void Menu::drawFooter() {
    std::string hints = G_A " Aceptar    " G_B " " + std::string(core_.loaded() ? "Volver al juego" : "Salir");
    if (tab_ == 0) hints += "    " G_Y " Load    " G_X " Opciones";
    if (tab_ == 2) hints += "    " G_ZL " " G_ZR " Categoría";
    hints += "    " G_L " " G_R " Secciones    Stick izq. Mover    Stick dcho. Desplazar";
    if (core_.loaded()) hints += "    " G_MINUS " + " G_PLUS " Menú";
    ImGui::PushFont(fontSmall_);
    ImGui::TextColored(C_MUTED, "%s", hints.c_str());
    ImGui::PopFont();
}

// Juego comprimido: panel con el progreso mientras se descomprime en la caché
void Menu::drawExtracting() {
    if (romarc::state() != romarc::State::Running) return;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 150));
    float w = std::min(io.DisplaySize.x * 0.6f, 900 * scale_), h = 170 * scale_;
    ImVec2 p0(io.DisplaySize.x * 0.5f - w * 0.5f, io.DisplaySize.y * 0.5f - h * 0.5f), p1(p0.x + w, p0.y + h);
    dl->AddRectFilled(p0, p1, col(ImVec4(0.10f, 0.11f, 0.16f, 0.97f)), 24 * scale_);
    dl->AddRect(p0, p1, col(C_ACCENT, 0.6f), 24 * scale_, 0, 2 * scale_);
    float pad = 30 * scale_;
    std::string title = "Descomprimiendo " + romarc::currentName();
    dl->PushClipRect(p0, p1, true);
    dl->AddText(ImVec2(p0.x + pad, p0.y + pad), col(C_TEXT), title.c_str());
    dl->PopClipRect();
    float pr = romarc::progress();
    ImVec2 b0(p0.x + pad, p1.y - pad - 22 * scale_), b1(p1.x - pad, p1.y - pad);
    dl->AddRectFilled(b0, b1, col(ImVec4(0.2f, 0.22f, 0.3f, 1)), 11 * scale_);
    if (pr > 0.f) dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * pr, b1.y), col(C_ACCENT), 11 * scale_);
    char pct[64]; snprintf(pct, sizeof pct, "%d %%  ·  solo la primera vez", (int)(pr * 100));
    dl->AddText(fontSmall_, fontSmall_->FontSize, ImVec2(p0.x + pad, b0.y - fontSmall_->FontSize - 10 * scale_), col(C_MUTED), pct);
}

void Menu::drawToast(float bottomY) {
    u64 now = armGetSystemTick();
    if (toast_.empty() || now >= toastUntil_) return;
    float since = (float)(armTicksToNs(now - toastStart_) / 1e9);
    float left = (float)(armTicksToNs(toastUntil_ - now) / 1e9);
    float a = std::min(easeOut(since / 0.2f), std::min(1.f, left / 0.4f));   // entra en 0,2 s, sale en 0,4 s
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 ts = ImGui::CalcTextSize(toast_.c_str());
    ImGuiIO& io = ImGui::GetIO();
    float padX = 28 * scale_, padY = 14 * scale_;
    float y = bottomY - (1.f - easeOut(since / 0.2f)) * 20 * scale_;
    ImVec2 p0(io.DisplaySize.x * 0.5f - ts.x * 0.5f - padX, y - ts.y - padY * 2);
    ImVec2 p1(io.DisplaySize.x * 0.5f + ts.x * 0.5f + padX, y);
    dl->AddRectFilled(p0, p1, col(ImVec4(0.10f, 0.11f, 0.16f, 0.94f), a), 40 * scale_);
    dl->AddRect(p0, p1, col(C_ACCENT, 0.6f * a), 40 * scale_, 0, 2 * scale_);
    dl->AddText(ImVec2(p0.x + padX, p0.y + padY), col(C_TEXT, a), toast_.c_str());
}

// ------------------------------------------------------------------ secciones
void Menu::drawLibrary() {
    if (!scanned_) { roms_ = paths::scanRoms(); scanned_ = true; refreshStatus(true); }
    Config& cfg = Config::get();
    bool grid = !strcmp(cfg.value("library_view"), "grid");
    float rightEdge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(fontTitle_); ImGui::Text("Biblioteca"); ImGui::PopFont();
    ImGui::SameLine(0, 16 * scale_);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (fontTitle_->FontSize - ImGui::GetFontSize()) * 0.5f);
    ImGui::TextColored(C_MUTED, "%zu juegos", roms_.size());
    std::string cm = covers::lastMessage();
    if (!cm.empty()) { ImGui::SameLine(); ImGui::TextColored(C_MUTED, "·  %s", cm.c_str()); }
    const char* viewLbl = grid ? "Ver en lista" : "Ver portadas";
    float bw1 = ImGui::CalcTextSize(viewLbl).x + ImGui::GetStyle().FramePadding.x * 2,
          bw2 = ImGui::CalcTextSize("Actualizar").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SameLine(rightEdge - bw1 - bw2 - 12 * scale_);
    if (ImGui::Button(viewLbl)) cfg.setIndex("library_view", grid ? 1 : 0);
    ImGui::SameLine();
    if (ImGui::Button("Actualizar")) { scanned_ = false; covers::retryMissing(); }

    if (biosMissing_) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.30f, 0.20f, 0.08f, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * scale_, 12 * scale_));
        ImGui::BeginChild("bios", ImVec2(0, ImGui::GetFontSize() * 3.4f), ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::TextColored(C_WARN, "Falta la BIOS de PlayStation");
        ImGui::TextWrapped("Copia scph5501.bin (USA), scph5500.bin (Japón) o scph5502.bin (Europa) en %s", paths::bios.c_str());
        ImGui::EndChild(); ImGui::PopStyleVar(); ImGui::PopStyleColor();
    }
    if (!error_.empty()) ImGui::TextColored(C_DANGER, "%s", error_.c_str());
    ImGui::Dummy(ImVec2(0, 4 * scale_));

    ImGui::BeginChild("roms", ImVec2(0, 0), 0, ImGuiWindowFlags_NoScrollWithMouse);
    touchScroll();
    if (roms_.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_TEXT, "Todavía no hay juegos.");
        ImGui::TextColored(C_MUTED, "1. Conecta la microSD al PC.\n2. Copia tus juegos (.chd, .cue + .bin, .pbp, .m3u, .iso o en .zip/.rar/.7z) en %s\n"
                                    "3. Vuelve aquí y toca \"Actualizar\".", paths::roms.c_str());
        ImGui::PopTextWrapPos();
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGuiIO& io = ImGui::GetIO();
    u64 d = input_.down();
    int cols = grid ? 5 : 1;               // 5 por fila con la letra más pequeña
    float gap = 22 * scale_;
    float availW = ImGui::GetContentRegionAvail().x;
    float cardW = grid ? (availW - gap * (cols - 1)) / cols : availW;
    float coverH = grid ? cardW : ImGui::GetFontSize() * 2.4f;
    float cardH = coverH;
    for (size_t i = 0; i < roms_.size(); i++) {
        const std::string& r = roms_[i];
        std::string name = paths::stem(r);
        // Cuadrícula: la fila crece lo necesario para mostrar el nombre COMPLETO del juego más largo
        if (grid && i % cols == 0) {
            float th = 0;
            for (size_t k = i; k < roms_.size() && k < i + cols; k++)
                th = std::max(th, fontSmall_->CalcTextSizeA(fontSmall_->FontSize, FLT_MAX, cardW - 8 * scale_,
                                                             paths::stem(roms_[k]).c_str()).y);
            cardH = coverH + th + 18 * scale_;
        }
        ImGui::PushID((int)i);
        if (grid && i % cols) ImGui::SameLine(0, gap);
        ImVec2 p = ImGui::GetCursorScreenPos();
        bool clicked = ImGui::Selectable("##rom", false, 0, ImVec2(cardW, cardH));
        bool hovered = ImGui::IsItemHovered();
        bool focused = (ImGui::IsItemFocused() && io.NavVisible) || hovered;
        bool visible = ImGui::IsRectVisible(p, ImVec2(p.x + cardW, p.y + cardH));
        // Mantener pulsado (táctil) o X (mando) = opciones del juego
        if (hovered && touchDown_ && !touchDragging_ && holdTime_ > 0.6f && !longFired_) {
            longFired_ = true; cancelClick_ = true; gameOptsOpen_ = true; gameOptsRom_ = r;
        }
        if (ImGui::IsItemFocused() && (d & HidNpadButton_X)) { gameOptsOpen_ = true; gameOptsRom_ = r; }
        if (ImGui::IsItemFocused() && (d & HidNpadButton_Y)) openLoad(r);
        // Píldora "Load" (arriba a la izquierda en portadas, a la izquierda del nombre en lista)
        const char* loadLbl = "Load";
        ImVec2 ls = ImGui::CalcTextSize(loadLbl);
        float lpx = 16 * scale_, lpy = 8 * scale_;
        ImVec2 l0, l1;
        if (grid) { l0 = ImVec2(p.x + 8 * scale_, p.y + 8 * scale_); }
        else {
            float th0 = cardH - 12 * scale_;
            l0 = ImVec2(p.x + 8 * scale_ + th0 + 18 * scale_ - 8 * scale_, p.y + (cardH - ls.y) * 0.5f - lpy);
        }
        l1 = ImVec2(l0.x + ls.x + lpx * 2, l0.y + ls.y + lpy * 2);
        if (clicked && !longFired_) {
            ImVec2 mp = io.MousePos;
            bool byTouch = ImGui::IsMouseReleased(ImGuiMouseButton_Left);   // con A (mando) siempre juega
            if (byTouch && mp.x >= l0.x - 10 * scale_ && mp.x <= l1.x + 10 * scale_ && mp.y >= l0.y - 10 * scale_ && mp.y <= l1.y + 10 * scale_)
                openLoad(r);
            else
                pendingRom = r, pendingStateSlot = -1;
        }
        if (visible) {
            float rad = 14 * scale_;
            if (grid) {
                ImVec2 c0 = p, c1(p.x + cardW, p.y + coverH);
                float asp = 1.f;
                covers::State st;
                uint64_t tex = covers::get(name, &asp, &st);
                if (focused) dl->AddRect(ImVec2(p.x - 5 * scale_, p.y - 5 * scale_), ImVec2(p.x + cardW + 5 * scale_, p.y + coverH + 5 * scale_),
                                         col(C_ACCENT), rad + 4 * scale_, 0, 3 * scale_);
                if (tex) {
                    // Encaja la portada en el cuadro sin deformarla
                    float bw = cardW, bh = coverH;
                    if (asp > 1.f) bh = cardW / asp; else bw = coverH * asp;
                    ImVec2 i0(p.x + (cardW - bw) * 0.5f, p.y + (coverH - bh) * 0.5f);
                    dl->AddRectFilled(c0, c1, col(ImVec4(0.06f, 0.07f, 0.10f, 1)), rad);
                    dl->AddImageRounded((ImTextureID)(uintptr_t)tex, i0, ImVec2(i0.x + bw, i0.y + bh), ImVec2(0, 0), ImVec2(1, 1),
                                        IM_COL32_WHITE, rad);
                } else {
                    // Portada provisional: degradado con la inicial del juego
                    dl->AddRectFilledMultiColor(c0, c1, col(ImVec4(0.22f, 0.20f, 0.42f, 1)), col(ImVec4(0.12f, 0.30f, 0.42f, 1)),
                                                col(ImVec4(0.08f, 0.10f, 0.18f, 1)), col(ImVec4(0.14f, 0.12f, 0.26f, 1)));
                    char ini[2] = {name.empty() ? '?' : (char)toupper(name[0]), 0};
                    ImGui::PushFont(fontTitle_);
                    ImVec2 isz = ImGui::CalcTextSize(ini);
                    dl->AddText(fontTitle_, fontTitle_->FontSize * 1.6f, ImVec2(p.x + (cardW - isz.x * 1.6f) * 0.5f, p.y + (coverH - isz.y * 1.6f) * 0.45f),
                                col(C_TEXT, 0.85f), ini);
                    ImGui::PopFont();
                    if (st == covers::State::Loading)
                        dl->AddText(ImVec2(p.x + 12 * scale_, p.y + coverH - ImGui::GetFontSize() - 10 * scale_), col(C_MUTED), "Buscando portada...");
                }
                // Botón "Load"
                dl->AddRectFilled(l0, l1, col(focused ? C_ACCENT : ImVec4(0.10f, 0.12f, 0.20f, 0.88f)), 10 * scale_);
                dl->AddRect(l0, l1, col(C_ACCENT, 0.9f), 10 * scale_, 0, 1.5f * scale_);
                dl->AddText(ImVec2(l0.x + lpx, l0.y + lpy), col(C_TEXT), loadLbl);
                // Título completo (la altura de la fila ya se ajustó a él)
                dl->AddText(fontSmall_, fontSmall_->FontSize, ImVec2(p.x + 4 * scale_, p.y + coverH + 8 * scale_),
                            col(focused ? C_TEXT : ImVec4(0.76f, 0.80f, 0.88f, 1)), name.c_str(), nullptr, cardW - 8 * scale_);
            } else {
                dl->AddRectFilled(p, ImVec2(p.x + cardW, p.y + cardH), col(focused ? C_PANEL2 : C_PANEL), 12 * scale_);
                float asp = 1.f;
                uint64_t tex = covers::get(name, &asp);
                float th = cardH - 12 * scale_, tw = th;
                ImVec2 t0(p.x + 8 * scale_, p.y + 6 * scale_);
                if (tex) dl->AddImageRounded((ImTextureID)(uintptr_t)tex, t0, ImVec2(t0.x + tw, t0.y + th), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 8 * scale_);
                else dl->AddRectFilled(t0, ImVec2(t0.x + tw, t0.y + th), col(ImVec4(0.20f, 0.20f, 0.36f, 1)), 8 * scale_);
                dl->AddRectFilled(l0, l1, col(focused ? C_ACCENT : ImVec4(0.25f, 0.27f, 0.36f, 1)), 10 * scale_);
                dl->AddText(ImVec2(l0.x + lpx, l0.y + lpy), col(C_TEXT), loadLbl);
                dl->AddText(ImVec2(l1.x + 22 * scale_, p.y + (cardH - ImGui::GetFontSize()) * 0.5f), col(C_TEXT), name.c_str());
            }
        }
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0, 20 * scale_));
    ImGui::EndChild();
}

void Menu::drawGameOptions() {
    if (gameOptsOpen_ && !ImGui::IsPopupOpen("gameopts")) ImGui::OpenPopup("gameopts");
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), 0, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.52f, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(30 * scale_, 26 * scale_));
    if (ImGui::BeginPopupModal("gameopts", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        std::string name = paths::stem(gameOptsRom_);
        float asp = 1.f;
        uint64_t tex = covers::get(name, &asp);
        float ch = ImGui::GetFontSize() * 7.f;
        if (tex) { ImGui::Image((ImTextureID)(uintptr_t)tex, ImVec2(ch * asp, ch)); ImGui::SameLine(); }
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
        ImGui::PushFont(fontTitle_); ImGui::TextWrapped("%s", name.c_str()); ImGui::PopFont();
        ImGui::TextColored(C_MUTED, "%s", paths::ext(gameOptsRom_).c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        ImGui::Dummy(ImVec2(0, 6 * scale_));
        float W = ImGui::GetContentRegionAvail().x, gap = ImGui::GetStyle().ItemSpacing.x;
        float third = (W - 2 * gap) / 3.f, bh = ImGui::GetFontSize() * 2.2f;
        bool close = (input_.down() & HidNpadButton_B) != 0;
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (BigButton("Jugar", C_ACCENT, W, bh * 1.1f)) { pendingRom = gameOptsRom_; pendingStateSlot = -1; close = true; }
        ImGui::Dummy(ImVec2(0, 4 * scale_));
        bool online = wasOnline_;
        ImGui::TextColored(C_ACCENT2, "Cambiar portada");
        ImGui::SameLine(); ImGui::TextColored(C_MUTED, online ? "(se descarga de internet)" : "(sin internet)");
        ImGui::BeginDisabled(!online);
        if (BigButton("Caja", C_PANEL2, third, bh)) { covers::replace(name, covers::Kind::Box); toast("Descargando portada (caja)..."); }
        ImGui::SameLine();
        if (BigButton("Pantalla de título", C_PANEL2, third, bh)) { covers::replace(name, covers::Kind::Title); toast("Descargando pantalla de título..."); }
        ImGui::SameLine();
        if (BigButton("Captura", C_PANEL2, third, bh)) { covers::replace(name, covers::Kind::Snap); toast("Descargando captura..."); }
        ImGui::EndDisabled();
        if (BigButton("Quitar portada", C_PANEL, W, bh)) { covers::remove(name); toast("Portada quitada"); }
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_MUTED, "Para usar tu propia imagen, copia desde el PC un archivo .png o .jpg llamado \"%s\" en %s",
                           name.c_str(), covers::folder().c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 4 * scale_));
        if (BigButton("Cerrar", C_PANEL2, W, bh)) close = true;
        if (close) { gameOptsOpen_ = false; ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

void Menu::drawGame() {
    ImGui::PushFont(fontTitle_); ImGui::Text("Juego"); ImGui::PopFont();
    if (!core_.loaded()) { ImGui::TextColored(C_MUTED, "No hay ningún juego cargado. Elige uno en la Biblioteca."); return; }
    ImGui::TextColored(C_MUTED, "%s", core_.gameStem().c_str());
    ImGui::Dummy(ImVec2(0, 6 * scale_));

    Config& c = Config::get();
    int slot = c.index("state_slot");
    float W = ImGui::GetContentRegionAvail().x, gap = ImGui::GetStyle().ItemSpacing.x;
    float half = (W - gap) * 0.5f, bh = ImGui::GetFontSize() * 2.2f;
    char buf[96];

    if (BigButton("Continuar", C_ACCENT, W, bh * 1.15f)) open = false;
    // Velocidad: normal (Play) o avance rápido x3, uno al lado del otro
    if (BigButton("\u25B6  Velocidad normal", turbo ? C_PANEL2 : ImVec4(0.18f, 0.45f, 0.32f, 1), half, bh)) {
        turbo = false; toast("Velocidad normal"); open = false;
    }
    ImGui::SameLine();
    if (BigButton("\u25B6\u25B6  Avance rápido x3", turbo ? ImVec4(0.18f, 0.45f, 0.32f, 1) : C_PANEL2, half, bh)) {
        turbo = true; toast("Avance rápido x3"); open = false;
    }
    ImGui::Dummy(ImVec2(0, 6 * scale_));
    if (BigButton("Reiniciar", C_PANEL2, half, bh)) { pendingReset = true; open = false; }
    ImGui::SameLine();
    if (BigButton("Captura de pantalla", C_PANEL2, half, bh)) { open = false; screenshotRequested = true; }

    snprintf(buf, sizeof buf, "Guardar estado  ·  ranura %d", slot);
    if (BigButton(buf, C_PANEL2, half, bh)) {
        toast(core_.saveState(slot) ? "Estado guardado en la ranura " + std::to_string(slot) : "Error al guardar el estado");
        refreshStatus(true);
    }
    ImGui::SameLine();
    snprintf(buf, sizeof buf, "Cargar estado  ·  ranura %d%s", slot, stateExists_[slot] ? "" : " (vacía)");
    if (BigButton(buf, C_PANEL2, half, bh)) {
        if (core_.loadState(slot)) { open = false; toast("Estado cargado"); } else toast("La ranura " + std::to_string(slot) + " está vacía");
    }
    if (BigButton("◀  Ranura anterior", C_PANEL, half, bh)) c.setIndex("state_slot", (slot + 9) % 10);
    ImGui::SameLine();
    if (BigButton("Ranura siguiente  ▶", C_PANEL, half, bh)) c.setIndex("state_slot", (slot + 1) % 10);

    if (core_.discCount() > 1) {
        snprintf(buf, sizeof buf, "Cambiar disco  ·  disco %u de %u", core_.discIndex() + 1, core_.discCount());
        if (BigButton(buf, C_PANEL2, W, bh)) {
            unsigned n = (core_.discIndex() + 1) % core_.discCount();
            toast(core_.swapDisc(n) ? "Disco " + std::to_string(n + 1) + " insertado" : "No se pudo cambiar el disco");
        }
    }
    if (BigButton("Guardar memory card ahora", C_PANEL2, half, bh)) { core_.flushMemcard(true); toast("Memory card guardada"); }
    ImGui::SameLine();
    if (BigButton("Cerrar juego", ImVec4(C_DANGER.x * 0.7f, C_DANGER.y * 0.7f, C_DANGER.z * 0.7f, 1), half, bh)) {
        pendingUnload = true; wantTab_ = 0; turbo = false;
    }
}

void Menu::drawSettings() {
    Config& c = Config::get();
    u64 d = input_.down();
    auto cats = c.categories();
    if (cat_ >= (int)cats.size()) cat_ = 0;
    if (!confirmOpen_ && !keepOpen_) {
        if (d & HidNpadButton_ZR) cat_ = (cat_ + 1) % cats.size();
        if (d & HidNpadButton_ZL) cat_ = (cat_ + (int)cats.size() - 1) % cats.size();
    }

    ImGui::PushFont(fontTitle_); ImGui::Text("Ajustes"); ImGui::PopFont();

    // Ámbito + Restaurar todo
    if (core_.loaded()) {
        bool game = c.editScope == Scope::Game;
        ImGui::TextColored(C_MUTED, "Editando:"); ImGui::SameLine();
        if (BigButton("Global", game ? C_PANEL2 : C_ACCENT, 0, 0)) c.editScope = Scope::Global;
        ImGui::SameLine();
        if (BigButton("Solo este juego", game ? C_ACCENT : C_PANEL2, 0, 0)) c.editScope = Scope::Game;
        ImGui::SameLine();
    }
    const char* allLabel = (core_.loaded() && c.editScope == Scope::Game) ? "Restaurar todo (este juego)" : "Restaurar todos los ajustes";
    if (BigButton(allLabel, ImVec4(0.35f, 0.17f, 0.20f, 1), 0, 0)) { confirmOpen_ = true; confirmCat_.clear(); }

    // Fichas de categoría
    ImGui::Dummy(ImVec2(0, 2 * scale_));
    float chipsEdge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    for (int i = 0; i < (int)cats.size(); i++) {
        if (i) ImGui::SameLine(0, 8 * scale_);
        if (i && ImGui::GetCursorPosX() + ImGui::CalcTextSize(cats[i].c_str()).x + 40 * scale_ > chipsEdge)
            ImGui::NewLine();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12 * scale_, 6 * scale_));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 30 * scale_);
        if (BigButton(cats[i].c_str(), i == cat_ ? C_ACCENT : C_PANEL, 0, 0)) cat_ = i;
        ImGui::PopStyleVar(2);
    }

    // Cambio de renderizador pendiente: solo se aplica al volver a abrir PSX-K2
    if (c.rendererPending()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.30f, 0.20f, 0.08f, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale_, 10 * scale_));
        float bh = ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.y * 2;
        ImGui::BeginChild("pending", ImVec2(0, bh + 20 * scale_), ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(C_WARN, "El renderizador cambiará al reiniciar PSX-K2");
        const char* lbl = "Reiniciar ahora";
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::CalcTextSize(lbl).x - ImGui::GetStyle().FramePadding.x * 2 - 16 * scale_);
        if (BigButton(lbl, C_ACCENT, 0, 0)) {
            if (core_.loaded()) core_.flushMemcard(true);   // al salir también se cierra el juego
            restartRequested = true; quit = true;
        }
        ImGui::EndChild(); ImGui::PopStyleVar(); ImGui::PopStyleColor();
    }

    // Restaurar esta categoría
    std::string catReset = "Restaurar " + cats[cat_];
    if (ImGui::Button(catReset.c_str())) { confirmOpen_ = true; confirmCat_ = cats[cat_]; }

    // Lista de opciones
    float helpH = fontSmall_->FontSize * 3.9f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10, 10));
    ImGui::BeginChild("opts", ImVec2(0, -helpH), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollWithMouse);
    touchScroll();
    help_ = "";
    ImGuiIO& io = ImGui::GetIO();
    float rowH = ImGui::GetFontSize() * 2.25f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (auto& o : c.defs()) {
        if (cats[cat_] != o.category) continue;
        if (!c.appliesToRenderer(o)) continue;          // no se muestra lo que no funciona con este renderer
        int idx = c.index(o.id), n = (int)o.choices.size();
        ImGui::PushID(o.id);
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = ImGui::GetContentRegionAvail().x;
        bool act = ImGui::Selectable("##opt", false, 0, ImVec2(w, rowH));
        bool foc = (ImGui::IsItemFocused() && io.NavVisible) || ImGui::IsItemHovered();
        bool viaTouch = act && !io.NavVisible;
        if (foc) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + rowH), col(C_PANEL2), 10 * scale_);
        else dl->AddLine(ImVec2(p.x + 12 * scale_, p.y + rowH), ImVec2(p.x + w - 12 * scale_, p.y + rowH), col(C_LINE), 1.f);
        float ty = p.y + (rowH - ImGui::GetFontSize()) * 0.5f;
        std::string label = std::string(c.isOverridden(o.id) ? "★ " : "") + o.label;
        dl->AddText(ImVec2(p.x + 16 * scale_, ty), col(C_TEXT), label.c_str());
        if (o.needsRestart) {
            float lx = p.x + 16 * scale_ + ImGui::CalcTextSize(label.c_str()).x + 12 * scale_;
            dl->AddText(ImVec2(lx, ty), col(C_MUTED), "· reinicia el juego");
        }
        // Valor en una "píldora" a la derecha
        std::string val = std::string("◀  ") + o.choices[idx].label + "  ▶";
        ImVec2 vs = ImGui::CalcTextSize(val.c_str());
        ImVec2 v1(p.x + w - 12 * scale_, p.y + rowH * 0.5f + vs.y * 0.5f + 6 * scale_);
        ImVec2 v0(v1.x - vs.x - 28 * scale_, p.y + rowH * 0.5f - vs.y * 0.5f - 6 * scale_);
        dl->AddRectFilled(v0, v1, col(foc ? C_ACCENT : C_PANEL2, foc ? 0.9f : 1.f), 30 * scale_);
        dl->AddText(ImVec2(v0.x + 14 * scale_, v0.y + 6 * scale_), col(C_TEXT), val.c_str());
        if ((ImGui::IsItemFocused() || ImGui::IsItemHovered()) && *o.help) help_ = o.help;
        if (ImGui::IsItemFocused() && io.NavVisible && !confirmOpen_ && !keepOpen_) {
            if (d & (HidNpadButton_Right | HidNpadButton_StickLRight)) changeOption(o, (idx + 1) % n);
            if (d & (HidNpadButton_Left | HidNpadButton_StickLLeft)) changeOption(o, (idx + n - 1) % n);
        }
        if (act) {
            // Táctil: tocar la mitad izquierda de la píldora resta, la derecha suma
            float mx = io.MouseClickedPos[0].x;
            bool left = viaTouch && mx >= v0.x && mx < (v0.x + v1.x) * 0.5f;
            changeOption(o, left ? (idx + n - 1) % n : (idx + 1) % n);
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 2 * scale_));
    ImGui::PushFont(fontSmall_);
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(C_MUTED, "%s", *help_ ? help_ : "★ = ajuste propio de este juego.  Los cambios se guardan solos.");
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
}

// Cambia una opción. Si es de resolución o de modo de pantalla, se aplica y se pide confirmación:
// "Conservar cambios" (A) o revertir con B o al acabar la cuenta atrás de 10 s.
void Menu::changeOption(const OptionDef& o, int idx) {
    Config& c = Config::get();
    static const char* kWatch[] = {"output_res", "internal_res", "screen_mode"};
    bool watch = false;
    for (auto* w : kWatch) if (!strcmp(o.id, w)) watch = true;
    if (!watch || keepOpen_) { c.setIndex(o.id, idx); return; }
    int old = c.index(o.id);
    if (old == idx) return;
    keepId_ = o.id; keepOldIdx_ = old;
    keepFrom_ = o.choices[old].label; keepTo_ = o.choices[idx].label;
    keepGameScope_ = c.editScope == Scope::Game && core_.loaded();
    keepHadOverride_ = c.isOverridden(o.id);
    c.setIndex(o.id, idx);
    keepOpen_ = true;
    keepDeadline_ = armGetSystemTick() + armNsToTicks(10000000000ULL);
}

void Menu::drawKeepChanges() {
    if (keepOpen_ && !ImGui::IsPopupOpen("keep")) ImGui::OpenPopup("keep");
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), 0, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.42f, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(30 * scale_, 26 * scale_));
    if (ImGui::BeginPopupModal("keep", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        Config& c = Config::get();
        const OptionDef* d = c.find(keepId_.c_str());
        u64 now = armGetSystemTick();
        double left = now >= keepDeadline_ ? 0.0 : armTicksToNs(keepDeadline_ - now) / 1e9;
        ImGui::PushFont(fontTitle_); ImGui::Text("¿Conservar los cambios?"); ImGui::PopFont();
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_MUTED, "%s: %s  \u2192  %s", d ? d->label : keepId_.c_str(), keepFrom_.c_str(), keepTo_.c_str());
        ImGui::Text("Se volverá a lo anterior en %d s si no confirmas.", (int)ceil(left));
        ImGui::PopTextWrapPos();
        // Barra de cuenta atrás
        ImVec2 p = ImGui::GetCursorScreenPos();
        float W = ImGui::GetContentRegionAvail().x, bh = 6 * scale_;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + W, p.y + bh), col(C_PANEL2), bh);
        dl->AddRectFilled(p, ImVec2(p.x + W * (float)(left / 10.0), p.y + bh), col(C_ACCENT), bh);
        ImGui::Dummy(ImVec2(W, bh + 10 * scale_));
        float w = (W - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        bool revert = (input_.down() & HidNpadButton_B) != 0 || left <= 0.0;
        bool keep = false;
        if (BigButton(G_B "  Revertir", C_PANEL2, w, 0)) revert = true;
        ImGui::SameLine();
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (BigButton(G_A "  Conservar cambios", C_ACCENT, w, 0)) keep = true;
        if (revert && !keep && d) {
            Scope prev = c.editScope;
            c.editScope = keepGameScope_ ? Scope::Game : Scope::Global;
            if (keepGameScope_ && !keepHadOverride_) c.removeOverride(keepId_.c_str());
            else c.setIndex(keepId_.c_str(), keepOldIdx_);
            c.editScope = prev;
            toast(std::string(d->label) + ": se restauró " + keepFrom_);
        } else if (keep) {
            toast("Cambios conservados");
        }
        if (revert || keep) { keepOpen_ = false; ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

void Menu::drawConfirm() {
    if (confirmOpen_ && !ImGui::IsPopupOpen("confirm")) ImGui::OpenPopup("confirm");
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), 0, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.42f, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(30 * scale_, 26 * scale_));
    if (ImGui::BeginPopupModal("confirm", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        Config& c = Config::get();
        bool game = core_.loaded() && c.editScope == Scope::Game;
        bool exitApp = confirmCat_ == "__salir__";
        ImGui::PushFont(fontTitle_);
        if (exitApp) ImGui::Text("¿Salir de PSX-K2?");
        else ImGui::Text("%s", confirmCat_.empty() ? "¿Restaurar todos los ajustes?" : ("¿Restaurar " + confirmCat_ + "?").c_str());
        ImGui::PopFont();
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(C_MUTED, "%s", exitApp ? "Se guardará la memory card y volverás al menú de homebrew."
                                        : game ? "Se borrarán los ajustes propios de este juego y volverá a usar los globales."
                                               : "Todas las opciones volverán a sus valores recomendados.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8 * scale_));
        float w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        bool cancel = (input_.down() & HidNpadButton_B) != 0;
        bool appearing = ImGui::IsWindowAppearing();
        if (appearing && !exitApp) ImGui::SetKeyboardFocusHere();
        if (BigButton("Cancelar", C_PANEL2, w, 0)) cancel = true;
        ImGui::SameLine();
        if (exitApp) {
            if (appearing) ImGui::SetKeyboardFocusHere();      // A sale directamente; B cancela
            if (BigButton("Salir", C_DANGER, w, 0)) { quit = true; cancel = true; }
        } else if (BigButton("Restaurar", C_DANGER, w, 0)) {
            c.resetCategory(confirmCat_.empty() ? nullptr : confirmCat_.c_str());
            toast(confirmCat_.empty() ? "Ajustes restaurados" : confirmCat_ + " restaurado");
            cancel = true;
        }
        if (cancel) { confirmOpen_ = false; ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

void Menu::drawInfo() {
    ImGui::PushFont(fontTitle_); ImGui::Text("Información"); ImGui::PopFont();
    ImGui::TextColored(C_MUTED, "PSX-K2 0.10.0  ·  Beetle PSX HW (GPLv2)  ·  libounce + OunceVK (%s)  ·  salida %dx%d",
                       video_.isVulkan() ? "Vulkan" : "OpenGL", video_.screenW(), video_.screenH());
    ImGui::TextColored(C_MUTED, "Pantalla: %s", video_.refreshStatus());
    ImGui::Dummy(ImVec2(0, 6 * scale_));
    BeginCard("keys", ImGui::GetFontSize() * 9.2f);
    ImGui::TextColored(C_ACCENT2, "Atajos durante el juego");
    ImGui::Text(G_MINUS " + " G_PLUS "            Abrir / cerrar este menú");
    ImGui::Text(G_MINUS " + " G_R "             Guardar estado        " G_MINUS " + " G_L "   Cargar estado");
    ImGui::Text(G_MINUS " + " G_ZR " (mantener)  Avance rápido");
    ImGui::Text(G_MINUS " + " G_Y "             Captura               " G_MINUS " + " G_X "   Siguiente disco");
    ImGui::Text(G_MINUS " + " G_PLUS " 2 s        Salir al hbmenu (emergencia)");
    EndCard();
    ImGui::Dummy(ImVec2(0, 4 * scale_));
    BeginCard("dirs", ImGui::GetFontSize() * 7.4f);
    ImGui::TextColored(C_ACCENT2, "Carpetas en la microSD");
    ImGui::TextColored(C_MUTED, "BIOS"); ImGui::SameLine(200 * scale_); ImGui::Text("%s", paths::bios.c_str());
    ImGui::TextColored(C_MUTED, "Juegos"); ImGui::SameLine(200 * scale_); ImGui::Text("%s", paths::roms.c_str());
    ImGui::TextColored(C_MUTED, "Memory cards"); ImGui::SameLine(200 * scale_); ImGui::Text("%s", paths::memcards.c_str());
    ImGui::TextColored(C_MUTED, "Estados"); ImGui::SameLine(200 * scale_); ImGui::Text("%s", paths::states.c_str());
    ImGui::TextColored(C_MUTED, "Capturas"); ImGui::SameLine(200 * scale_); ImGui::Text("%s", paths::screenshots.c_str());
    EndCard();

}

// ------------------------------------------------------------------ frame
// ------------------------------------------------------------------ fondo
bool Menu::loadBackgroundImage() {
    if (bgTex_ && bgGen_ == video_.textureGeneration()) return true;
    if (bgTex_ && bgGen_ != video_.textureGeneration()) bgTex_ = 0;   // el dispositivo cambió: la textura ya no existe
    if (bgTried_) return false;
    bgTried_ = true;
    for (const char* name : {"/fondo.png", "/fondo.jpg", "/fondo.jpeg"}) {
        std::vector<unsigned char> file;
        if (!paths::readFile(paths::root + name, file)) continue;
        int w, h, n;
        unsigned char* px = stbi_load_from_memory(file.data(), (int)file.size(), &w, &h, &n, 4);
        if (!px) { LOGI("[ui] %s no es una imagen válida", name + 1); continue; }
        bgTex_ = video_.createTexture(px, w, h);
        stbi_image_free(px);
        if (!bgTex_) continue;
        bgW_ = w; bgH_ = h; bgGen_ = video_.textureGeneration();
        LOGI("[ui] fondo propio %s (%dx%d)", name + 1, w, h);
        return true;
    }
    toast("No hay fondo.png ni fondo.jpg en " + paths::root);
    return false;
}

void Menu::drawBackground() {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImGuiIO& io = ImGui::GetIO();
    ImVec2 S = io.DisplaySize;
    const char* mode = Config::get().value("ui_background");
    if (strcmp(mode, "image")) bgTried_ = false;     // al volver a elegir "Imagen propia" se busca otra vez
    if (!strcmp(mode, "image") && loadBackgroundImage()) {
        // Cubre toda la pantalla sin deformar (recorta lo que sobra) y se oscurece para leer el texto
        float sa = S.x / S.y, ia = (float)bgW_ / bgH_;
        ImVec2 uv0(0, 0), uv1(1, 1);
        if (ia > sa) { float k = sa / ia; uv0.x = (1 - k) * 0.5f; uv1.x = 1 - uv0.x; }
        else { float k = ia / sa; uv0.y = (1 - k) * 0.5f; uv1.y = 1 - uv0.y; }
        dl->AddImage((ImTextureID)(uintptr_t)bgTex_, ImVec2(0, 0), S, uv0, uv1);
        dl->AddRectFilled(ImVec2(0, 0), S, col(ImVec4(0.02f, 0.03f, 0.07f, 0.55f)));
        return;
    }
    // Degradado base, medianoche
    dl->AddRectFilledMultiColor(ImVec2(0, 0), S, col(ImVec4(0.050f, 0.078f, 0.180f, 1)), col(ImVec4(0.067f, 0.090f, 0.220f, 1)),
                                col(ImVec4(0.027f, 0.039f, 0.090f, 1)), col(ImVec4(0.035f, 0.051f, 0.122f, 1)));
    if (!strcmp(mode, "plain")) return;
    bgTime_ += io.DeltaTime;
    float t = bgTime_;
    // Luces suaves que flotan muy despacio (círculos concéntricos casi transparentes = brillo difuso)
    struct Blob { ImVec4 c; float x, y, r, sx, sy; } blobs[3] = {
        {ImVec4(0.30f, 0.51f, 1.00f, 1), 0.22f, 0.30f, 0.42f, 0.050f, 0.037f},
        {ImVec4(0.47f, 0.36f, 0.95f, 1), 0.80f, 0.72f, 0.46f, 0.031f, 0.043f},
        {ImVec4(0.16f, 0.70f, 0.90f, 1), 0.62f, 0.18f, 0.30f, 0.041f, 0.027f}};
    for (auto& b : blobs) {
        ImVec2 c(S.x * (b.x + 0.10f * sinf(t * b.sx * 6.283f)), S.y * (b.y + 0.12f * cosf(t * b.sy * 6.283f)));
        float R = S.y * b.r;
        for (int i = 0; i < 18; i++) {
            float r = R * (1.f - i / 18.f);
            dl->AddCircleFilled(c, r, col(b.c, 0.011f), 64);
        }
    }
    // Rejilla de puntos muy tenue
    float sp = 46 * scale_;
    float off = fmodf(t * 6 * scale_, sp);
    for (float y = -sp + off; y < S.y + sp; y += sp)
        for (float x = 0; x < S.x; x += sp) dl->AddCircleFilled(ImVec2(x, y), 1.3f * scale_, col(ImVec4(1, 1, 1, 0.045f)), 6);
}

void Menu::draw() {
    feedInput();
    refreshStatus(false);
    covers::pump();
    ImGuiIO& io = ImGui::GetIO();
    if (!wasOpen_) { openAnim_ = 0.f; wasOpen_ = true; }
    openAnim_ = std::min(1.f, openAnim_ + io.DeltaTime / 0.22f);
    tabAnim_ = std::min(1.f, tabAnim_ + io.DeltaTime / 0.18f);
    float e = easeOut(openAnim_);

    bool popupBefore = confirmOpen_ || gameOptsOpen_ || keepOpen_;   // B que cierra un diálogo no cierra también el menú
    video_.imguiNewFrame();
    ImGui::NewFrame();
    video_.addGameLayer();
    // Detrás de la interfaz: el juego en pausa oscurecido, o el fondo elegido si no hay juego
    if (core_.loaded())
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, col(ImVec4(0, 0, 0, 0.50f), e));
    else
        drawBackground();
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(C_BG.x, C_BG.y, C_BG.z, core_.loaded() ? 0.72f : 0.30f));

    // A pantalla completa: aprovecha todo el panel (antes había un marco del 3,5 %)
    ImVec2 pos(0, (1.f - e) * 24 * scale_);
    ImVec2 size(io.DisplaySize.x, io.DisplaySize.y);
    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, e);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26 * scale_, 8 * scale_));
    ImGui::PushFont(fontBody_);
    ImGui::Begin("PSX-K2", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    drawHeader();
    {   // línea bajo la cabecera, de borde a borde
        ImVec2 wp = ImGui::GetWindowPos(); float y = ImGui::GetCursorScreenPos().y;
        ImGui::GetWindowDrawList()->AddLine(ImVec2(wp.x, y), ImVec2(wp.x + size.x, y), col(C_LINE), 1.5f * scale_);
    }
    ImGui::Dummy(ImVec2(0, 4 * scale_));

    if (wantTab_ >= 0 && wantTab_ != tab_) {
        if (!(wantTab_ == 1 && !core_.loaded())) { tab_ = wantTab_; tabAnim_ = 0.f; ImGui::SetNavCursorVisible(true); }
        else if (wantTab_ == 1) { tab_ = (tab_ == 0) ? 2 : 0; tabAnim_ = 0.f; }   // saltar "Juego" sin juego
    }
    wantTab_ = -1;

    float footerH = fontSmall_->FontSize * 2.0f;
    float bodyH = ImGui::GetContentRegionAvail().y - footerH;
    float sideW = std::max(size.x * 0.15f, ImGui::CalcTextSize("Información").x + 70 * scale_);
    ImGui::BeginChild("bodyrow", ImVec2(0, bodyH));
    drawSidebar(sideW);
    ImGui::SameLine(0, 26 * scale_);
    float te = easeOut(tabAnim_);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, e * (0.35f + 0.65f * te));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (1.f - te) * 24 * scale_);
    if (refocusContent_ || sidebarFocused_) { ImGui::SetNextWindowFocus(); refocusContent_ = false; }
    ImGui::BeginChild("content", ImVec2(0, 0), 0, ImGuiWindowFlags_NoScrollWithMouse);
    if (tab_ != 0 && tab_ != 2) touchScroll();
    if (tab_ == 0) drawLibrary(); else if (tab_ == 1) drawGame(); else if (tab_ == 2) drawSettings(); else drawInfo();
    drawConfirm();
    drawGameOptions();
    drawLoadPanel();
    drawKeepChanges();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::EndChild();

    {
        ImVec2 wp = ImGui::GetWindowPos(); float y = ImGui::GetCursorScreenPos().y;
        ImGui::GetWindowDrawList()->AddLine(ImVec2(wp.x, y), ImVec2(wp.x + size.x, y), col(C_LINE), 1.5f * scale_);
    }
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + fontSmall_->FontSize * 0.45f);
    drawFooter();
    ImGui::End();
    drawToast(io.DisplaySize.y - footerH - 40 * scale_);
    drawExtracting();
    ImGui::PopFont();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    ImGui::Render();
    video_.imguiRender(ImGui::GetDrawData());
    // B: con juego vuelve al juego; sin juego pregunta si salir de PSX-K2 (A confirma)
    if ((input_.down() & HidNpadButton_B) && !popupBefore && !confirmOpen_ && !gameOptsOpen_ && !keepOpen_) {
        if (core_.loaded()) open = false;
        else { confirmOpen_ = true; confirmCat_ = "__salir__"; }
    }
    if (!open) wasOpen_ = false;
    if (nextClaim_ && !scrollClaim_) scrollClaim_ = nextClaim_;   // la ventana que se arrastra queda fijada
}

void Menu::drawOsd() {
    Config& c = Config::get();
    bool exclusive = !strcmp(c.value("screen_mode"), "exclusive");   // exclusiva: sin superposiciones
    bool detailed = !strcmp(c.value("show_fps"), "detailed") && !exclusive;
    bool fps = (c.isOn("show_fps") || turbo || detailed) && !exclusive;
    bool t = !exclusive && !toast_.empty() && armGetSystemTick() < toastUntil_;
    if (!fps && !t && !video_.isVulkan()) return;   // en Vulkan el juego se dibuja con este mismo pase
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)video_.screenW(), (float)video_.screenH());
    io.DeltaTime = 1.f / 60.f;
    wasOpen_ = false;
    video_.imguiNewFrame();
    ImGui::NewFrame();
    video_.addGameLayer();
    ImGui::PushFont(fontBody_);
    if (fps) {
        char b[48];
        // FPS = frames emulados; Hz = imágenes que recibe la pantalla (120 con BFI o frames intermedios)
        unsigned hz = video_.presentHz();
        if (turbo) snprintf(b, sizeof b, "\u25B6\u25B6 x3   %.0f FPS", core_.fps());
        else if (hz != 60) snprintf(b, sizeof b, "%.0f FPS  \u00B7  %u Hz", core_.fps(), hz);
        else snprintf(b, sizeof b, "%.0f FPS", core_.fps());
        ImVec2 ts = ImGui::CalcTextSize(b);
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImVec2 p1(io.DisplaySize.x - 20 * scale_, 20 * scale_ + ts.y + 16 * scale_);
        ImVec2 p0(p1.x - ts.x - 32 * scale_, 20 * scale_);
        ImVec4 fc = core_.fps() >= 58.f ? ImVec4(0.45f, 0.90f, 0.55f, 1) : core_.fps() >= 50.f ? C_WARN : C_DANGER;
        dl->AddRectFilled(p0, p1, col(ImVec4(0, 0, 0, 0.55f)), 30 * scale_);
        dl->AddText(ImVec2(p0.x + 16 * scale_, p0.y + 8 * scale_), col(fc), b);
    }
    if (detailed) drawPerfPanel();
    if (t) drawToast(io.DisplaySize.y - 40 * scale_);
    ImGui::PopFont();
    ImGui::Render();
    video_.imguiRender(ImGui::GetDrawData());
}

// Panel del monitor de rendimiento (arriba a la izquierda, letra pequeña)
void Menu::drawPerfPanel() {
    const perf::Stats& ps = perf::get();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* f = fontSmall_;
    float fs = f->FontSize, lh = fs * 1.25f, pad = 14 * scale_;
    float W = 330 * scale_, gh = 46 * scale_;
    struct Row { const char* name; perf::Stage st; ImVec4 c; } rows[] = {
        {"Emulación (CPU)", perf::Emu, ImVec4(0.30f, 0.51f, 1.00f, 1)},
        {"Interfaz", perf::Ui, ImVec4(0.56f, 0.69f, 1.00f, 1)},
        {"Espera VSync / GPU", perf::Wait, ImVec4(0.58f, 0.63f, 0.74f, 1)},
        {"Envío a pantalla", perf::Submit, ImVec4(0.75f, 0.55f, 0.95f, 1)},
    };
    int n = 4;
    float H = pad * 2 + lh * (n + 4) + gh + 8 * scale_;
    ImVec2 p0(20 * scale_, 20 * scale_), p1(p0.x + W, p0.y + H);
    dl->AddRectFilled(p0, p1, col(ImVec4(0.02f, 0.03f, 0.07f, 0.78f)), 14 * scale_);
    float x = p0.x + pad, y = p0.y + pad, xr = p1.x - pad;
    char b[96];
    auto right = [&](const char* txt, float yy, ImU32 cc) {
        float tw = f->CalcTextSizeA(fs, FLT_MAX, 0, txt).x;
        dl->AddText(f, fs, ImVec2(xr - tw, yy), cc, txt);
    };
    // Total del frame contra el presupuesto de 16,7 ms
    float fr = ps.avg[perf::Frame];
    dl->AddText(f, fs, ImVec2(x, y), col(C_TEXT), "Frame");
    snprintf(b, sizeof b, "%.1f ms  (pico %.1f)", fr, ps.peak[perf::Frame]);
    right(b, y, col(ps.peak[perf::Frame] > 17.5f ? C_WARN : C_TEXT));
    y += lh;
    // Gráfica de los últimos 2 s: línea de 16,7 ms como referencia
    ImVec2 g0(x, y + 2 * scale_), g1(xr, y + 2 * scale_ + gh);
    dl->AddRectFilled(g0, g1, col(ImVec4(1, 1, 1, 0.04f)), 6 * scale_);
    float maxMs = 33.4f, bw = (g1.x - g0.x) / perf::kHist;
    float ref = g1.y - (16.7f / maxMs) * gh;
    dl->AddLine(ImVec2(g0.x, ref), ImVec2(g1.x, ref), col(ImVec4(1, 1, 1, 0.18f)), 1.f);
    for (int i = 0; i < perf::kHist; i++) {
        float v = ps.frameHist[(ps.histPos + i) % perf::kHist];
        float hgt = std::min(v / maxMs, 1.f) * gh;
        ImVec4 c = v > 17.5f ? C_DANGER : C_ACCENT;
        dl->AddRectFilled(ImVec2(g0.x + i * bw, g1.y - hgt), ImVec2(g0.x + (i + 1) * bw - 1, g1.y), col(c, 0.85f));
    }
    y += gh + 8 * scale_;
    for (int i = 0; i < n; i++) {
        dl->AddRectFilled(ImVec2(x, y + fs * 0.3f), ImVec2(x + fs * 0.5f, y + fs * 0.8f), col(rows[i].c), 2 * scale_);
        dl->AddText(f, fs, ImVec2(x + fs * 0.8f, y), col(ImVec4(0.79f, 0.82f, 0.90f, 1)), rows[i].name);
        snprintf(b, sizeof b, "%.1f ms", ps.avg[rows[i].st]);
        right(b, y, col(C_TEXT));
        y += lh;
    }
    dl->AddText(f, fs, ImVec2(x, y), col(ImVec4(0.79f, 0.82f, 0.90f, 1)), "GPU de PSX-K2 (filtros, interfaz)");
    snprintf(b, sizeof b, "%.1f ms", video_.gpuMs());
    right(b, y, col(C_TEXT));
    y += lh;
    dl->AddText(f, fs, ImVec2(x, y), col(ImVec4(0.79f, 0.82f, 0.90f, 1)), "Memoria");
    if (ps.memTotal) snprintf(b, sizeof b, "%llu / %llu MB", ps.memUsed >> 20, ps.memTotal >> 20);
    else snprintf(b, sizeof b, "\u2026");
    right(b, y, col(C_TEXT));
    y += lh;
    snprintf(b, sizeof b, "%s  \u00B7  %ux%u", video_.isVulkan() ? "Vulkan" : "OpenGL", video_.screenW(), video_.screenH());
    dl->AddText(f, fs, ImVec2(x, y), col(C_MUTED), b);
}

// ------------------------------------------------------------------ Load (estados del juego)
void Menu::openLoad(const std::string& rom) {
    closeLoad();
    loadRom_ = rom; loadOpen_ = true;
    std::string stem = paths::stem(rom);
    unsigned gen = video_.textureGeneration();
    for (int i = 0; i < 10; i++) {
        SlotInfo& si = loadSlots_[i];
        std::string sp = paths::statePath(stem, i);
        struct stat st;
        if (stat(sp.c_str(), &st) != 0) continue;
        si.exists = true;
        char when[48];
        strftime(when, sizeof when, "%d/%m/%Y  %H:%M", localtime(&st.st_mtime));
        si.when = when;
        std::vector<unsigned char> file;
        if (paths::readFile(sp + ".png", file)) {
            int w, h, n;
            unsigned char* px = stbi_load_from_memory(file.data(), (int)file.size(), &w, &h, &n, 4);
            if (px) { si.tex = video_.createTexture(px, w, h); si.gen = gen; stbi_image_free(px); }
        }
    }
}

void Menu::closeLoad() {
    unsigned gen = video_.textureGeneration();
    for (auto& si : loadSlots_) {
        if (si.tex && si.gen == gen) video_.destroyTexture(si.tex);
        si = SlotInfo();
    }
    loadOpen_ = false;
}

void Menu::drawLoadPanel() {
    if (loadOpen_ && !ImGui::IsPopupOpen("loadpanel")) ImGui::OpenPopup("loadpanel");
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), 0, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.78f, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(30 * scale_, 24 * scale_));
    if (ImGui::BeginPopupModal("loadpanel", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize)) {
        std::string name = paths::stem(loadRom_);
        bool close = (input_.down() & HidNpadButton_B) != 0;
        ImGui::PushFont(fontTitle_); ImGui::TextWrapped("%s", name.c_str()); ImGui::PopFont();
        bool any = false;
        for (auto& si : loadSlots_) any |= si.exists;
        ImGui::TextColored(C_MUTED, any ? "Elige dónde seguir, o empieza desde el boot con tu memory card."
                                        : "Este juego no tiene estados guardados todavía.");
        ImGui::Dummy(ImVec2(0, 6 * scale_));

        unsigned gen = video_.textureGeneration();
        const int cols = 5;
        float W = ImGui::GetContentRegionAvail().x, gap = 16 * scale_;
        float cw = (W - gap * (cols - 1)) / cols, ch = cw * 0.75f;
        bool focusSet = false;
        for (int i = 0; i < 10; i++) {
            SlotInfo& si = loadSlots_[i];
            if (i % cols) ImGui::SameLine(0, gap);
            ImGui::PushID(i);
            ImGui::BeginGroup();
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::BeginDisabled(!si.exists);
            bool clicked = ImGui::Selectable("##slot", false, 0, ImVec2(cw, ch + ImGui::GetFontSize() * 2.3f));
            ImGui::EndDisabled();
            if (si.exists && !focusSet && ImGui::IsWindowAppearing()) { ImGui::SetItemDefaultFocus(); focusSet = true; }
            bool foc = ImGui::IsItemFocused() || ImGui::IsItemHovered();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 c1(p.x + cw, p.y + ch);
            if (si.tex && si.gen == gen)
                dl->AddImageRounded((ImTextureID)(uintptr_t)si.tex, p, c1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 10 * scale_);
            else
                dl->AddRectFilled(p, c1, col(si.exists ? ImVec4(0.16f, 0.18f, 0.28f, 1) : ImVec4(0.10f, 0.11f, 0.16f, 1)), 10 * scale_);
            if (!si.exists) {
                ImVec2 ts = ImGui::CalcTextSize("Vacía");
                dl->AddText(ImVec2(p.x + (cw - ts.x) * 0.5f, p.y + (ch - ts.y) * 0.5f), col(C_MUTED, 0.7f), "Vacía");
            }
            if (foc && si.exists) dl->AddRect(ImVec2(p.x - 4 * scale_, p.y - 4 * scale_), ImVec2(c1.x + 4 * scale_, c1.y + 4 * scale_),
                                              col(C_ACCENT), 12 * scale_, 0, 3 * scale_);
            char lbl[32]; snprintf(lbl, sizeof lbl, "Ranura %d", i);
            dl->AddText(ImVec2(p.x + 2 * scale_, c1.y + 6 * scale_), col(si.exists ? C_TEXT : C_MUTED), lbl);
            if (si.exists)
                dl->AddText(fontSmall_, fontSmall_->FontSize, ImVec2(p.x + 2 * scale_, c1.y + 8 * scale_ + ImGui::GetFontSize()),
                            col(C_MUTED), si.when.c_str());
            ImGui::EndGroup();
            ImGui::PopID();
            if (clicked && si.exists) { pendingRom = loadRom_; pendingStateSlot = i; close = true; }
        }
        ImGui::Dummy(ImVec2(0, 8 * scale_));
        float bh = ImGui::GetFontSize() * 2.2f, half = (W - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        if (!any && ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (BigButton("Empezar desde el boot", C_ACCENT, half, bh)) { pendingRom = loadRom_; pendingStateSlot = -1; close = true; }
        ImGui::SameLine();
        if (BigButton("Cerrar", C_PANEL2, half, bh)) close = true;
        ImGui::TextColored(C_MUTED, "Desde el boot: el juego arranca normal y usa tu memory card virtual.");
        if (close) { ImGui::CloseCurrentPopup(); closeLoad(); }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}
