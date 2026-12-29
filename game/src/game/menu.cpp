// "Switch Settings" in the game's own menus, drawn by the game: a third row on the "Options" page of the main menu and
// of the pause menu opens our pages. How the game builds such a page (measured 2026-12-27, addresses of default.xbe):
//
// A menu scene is a model whose nodes are named "UI_W<page>_<type>_<name>": Hed = title, Men_O = row with two choices,
// Men_N = row to press, Txt = text, Spr = picture. 0x24B8F0(scene, model) walks the node list once and makes a widget
// for each; texts come by name from the scene's text file (0x3F9CB0), the byte behind a choice from 0x24EB40. So our
// pages are more nodes in that list: PortMenu copies the list, adds ours and lets the game build all of it. Nothing of
// the game's files is changed or stored, and none of our values goes into its saves.
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "host.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "menu_defs.h"
#include "xdk/hle.h"

using kernel::CallGuest;
using kernel::HostPtr;
using kernel::R32;
using kernel::W32;

X86_EXTERN_FUNC(__imp__sub_0024B8F0);
X86_EXTERN_FUNC(__imp__sub_003F9CB0);
X86_EXTERN_FUNC(__imp__sub_00248C10);
X86_EXTERN_FUNC(__imp__sub_00249540);
X86_EXTERN_FUNC(__imp__sub_00249620);
X86_EXTERN_FUNC(__imp__sub_00249D00);
X86_EXTERN_FUNC(__imp__sub_0024D090);
X86_EXTERN_FUNC(__imp__sub_0024F480);
X86_EXTERN_FUNC(__imp__sub_00203B50);

namespace {

constexpr uint32_t kNothing = 0xFFFFFFFF;

enum Page { kRoot, kDisplay, kPerformance, kControls, kPages, kNoPage = -1 };
// page letters after the game's last one ('W'); a page's number is letter - 0x37
constexpr char kPageLetter[kPages] = {'X', 'Y', 'Z', '['};
constexpr uint32_t PageNumber(int page) { return uint32_t(kPageLetter[page]) - 0x37; }

struct Row {
    int page;
    const char* id;
    const char16_t* label;
    uint32_t action;                        // kNothing: a row to press
    const char16_t *off = u"", *on = u"";   // the choices for 0 (left) and 1 (right)
    int opens = kNoPage;
    const char16_t* third = nullptr;        // a choice for 2, right of the other two
    float move = 0, spread = 0;             // moves both choices, and the second one more; in row sizes
};
constexpr uint32_t kReset = 0xFFFFFFFE;
const Row kRows[] = {
    {kRoot, "NX_DISPLAY", u"Display", kNothing, u"", u"", kDisplay},
    {kRoot, "NX_PERFORMANCE", u"Performance", kNothing, u"", u"", kPerformance},
    {kRoot, "NX_CONTROLS", u"Controls", kNothing, u"", u"", kControls},
    {kDisplay, "NX_ASPECT", u"Aspect Ratio", port_menu::kAspectRatio, u"4:3", u"Stretched", kNoPage, nullptr, -1.5f, 0.6f},
    {kDisplay, "NX_FRAMERATE", u"Frame Rate", port_menu::kFramerate, u"30", u"Unlocked", kNoPage, nullptr, -1.5f, 0.6f},
    {kDisplay, "NX_FRAMEGEN", u"Frame Generation", port_menu::kFrameGeneration, u"Off", u"2x"},
    {kPerformance, "NX_RESOLUTION", u"Resolution", port_menu::kRenderScale, u"480p", u"720p", kNoPage, u"960p", -2.6f},
    {kPerformance, "NX_BOOST", u"GPU Boost", port_menu::kGpuBoost, u"Off", u"On"},
    {kPerformance, "NX_DRAWCOPY", u"Fast Vertex Copy", port_menu::kDrawCopy, u"Off", u"On"},
    {kPerformance, "NX_REUSE", u"Reuse Constants", port_menu::kReuseConstants, u"Off", u"On"},
    {kPerformance, "NX_GEOCACHE", u"Geometry Cache", port_menu::kGeometryCache, u"Off", u"On"},
    {kPerformance, "NX_STATE", u"State Tracking", port_menu::kStateTracking, u"Off", u"On"},
    {kPerformance, "NX_PUSH", u"Partial Constants", port_menu::kConstantPush, u"Off", u"On"},
    {kPerformance, "NX_RESET", u"Reset", kReset},
    {kControls, "NX_BUTTONS", u"Button Layout", port_menu::kButtonLayout, u"Xbox", u"Nintendo"},
};
constexpr int kRowCount = sizeof(kRows) / sizeof(kRows[0]);

struct Label {
    const char* id;
    const char16_t* text;
};
const Label kLabels[] = {
    {"NX_ENTRY", u"Switch Settings"},      {"NX_T_ROOT", u"Switch Settings"}, {"NX_T_DISPLAY", u"Display"},
    {"NX_T_PERFORMANCE", u"Performance"},  {"NX_T_CONTROLS", u"Controls"},    {"NX_RESTART", u"Cache, Tracking and Partial need a restart"},
    {"NX_SELECT", u"Select"},
};
constexpr const char* kTitleId[kPages] = {"NX_T_ROOT", "NX_T_DISPLAY", "NX_T_PERFORMANCE", "NX_T_CONTROLS"};

// where things go, in the units of the scene's nodes
struct Layout {
    float title_x, title_y, title_size;
    float row_x, row_y, row_step, row_size;
    float column;        // moves the choices right
    float second;        // moves the second choice right
    float note_x, note_y, note_size;
    float entry_y, entry_size;  // the row on the game's own page
};

// one of the two menus that have an "Options" page
struct Menu {
    uint32_t scene_ptr;    // the game's variable with the scene's holder
    uint32_t page = 0;     // number of its "Options" page
    int entry = 0;         // index of our row there
    uint32_t scene = 0;
    int level = kNoPage;   // our open page
    uint32_t widget[kRowCount] = {};
};
Menu g_main{0x85E550}, g_pause{0x85E554};
Menu* g_building = nullptr;
const Layout* g_layout = nullptr;
int g_row = -1;  // the row whose texts the game is asking for

const Layout kMainLayout = {-310, 330, 80, -400, 190, 78, 44, 150, 55, -400, -455, 34, -323.343f, 60};
const Layout kPauseLayout = {-150, 80, 19, -150, 54, 16, 13, 40, 15, -150, -76, 8, -70, 15};

// guest memory of ours: texts and names once, values, and the node list of the scene being built
uint32_t g_text[kRowCount][4], g_label[sizeof(kLabels) / sizeof(kLabels[0])], g_zero, g_values, g_holder;

uint32_t GuestText(const char16_t* s) {
    uint32_t n = 0;
    while (s[n]) n++;
    uint32_t p = mem::AllocSystem((n + 1) * 2);
    std::memcpy(HostPtr(p), s, (n + 1) * 2);
    return p;
}
uint32_t GuestName(const std::string& s) {
    uint32_t p = mem::AllocSystem(uint32_t(s.size()) + 1);
    std::memcpy(HostPtr(p), s.c_str(), s.size() + 1);
    return p;
}
uint8_t& Value(int row) { return static_cast<uint8_t*>(HostPtr(g_values))[row]; }
bool HasValue(int row) { return kRows[row].action < kReset; }

void Prepare() {
    if (g_values) return;
    for (int i = 0; i < kRowCount; i++) {
        g_text[i][0] = GuestText(kRows[i].label);
        g_text[i][1] = GuestText(kRows[i].off);
        g_text[i][2] = GuestText(kRows[i].on);
        if (kRows[i].third) g_text[i][3] = GuestText(kRows[i].third);
    }
    for (size_t i = 0; i < sizeof(kLabels) / sizeof(kLabels[0]); i++) g_label[i] = GuestText(kLabels[i].text);
    g_zero = GuestText(u"0");
    g_holder = mem::AllocSystem(4);
    g_values = mem::AllocSystem(kRowCount);
}

// the game's node: position, position again, size, four fields that are the same for all
struct NodeData {
    float pos[3], pos2[3], size;
    uint32_t rest[4];
};
static_assert(sizeof(NodeData) == 44);

struct NodeList {
    std::vector<uint32_t> entries;  // name, 0, data
    std::vector<uint32_t> owned;
    void Add(const std::string& name, const NodeData& like, float x, float y, float size) {
        NodeData d = like;
        d.pos[0] = d.pos2[0] = x;
        d.pos[1] = d.pos2[1] = y;
        d.size = size;
        uint32_t p = mem::AllocSystem(sizeof(d));
        std::memcpy(HostPtr(p), &d, sizeof(d));
        entries.insert(entries.end(), {GuestName(name), 0, p});
    }
};

NodeData DataOf(uint32_t p) {
    NodeData d;
    std::memcpy(&d, HostPtr(p), sizeof(d));
    return d;
}

// the pages' widget list keeps the last selection at +0x14
uint32_t PageObject(uint32_t scene, uint32_t page) {
    uint32_t first = R32(scene + 0x14), last = R32(scene + 0x18), objects = R32(scene + 4);
    for (uint32_t p = first; p != last; p += 4)
        if (R32(p) == page) return R32(objects + (p - first));
    return 0;
}
int Selected(uint32_t scene, uint32_t page) {
    uint32_t o = PageObject(scene, page);
    return o ? int(R32(o + 0x14)) : -1;
}

void PlaySound(X86Context& ctx, uint32_t id) {
    uint32_t bank = R32(R32(0x847024) + 0x40);
    uint32_t eax = ctx.eax, ecx = ctx.ecx, edx = ctx.edx;
    ctx.eax = ctx.edx = kNothing;
    ctx.ecx = id;
    CallGuest(ctx, 0x22D90, {bank, 4, 0, 0, kNothing, kNothing, 0, 0});
    ctx.eax = eax, ctx.ecx = ecx, ctx.edx = edx;
}

// adds our nodes to the model's list; false if the scene has no options page
bool AddNodes(X86Context& ctx, Menu& m, const Layout& l, uint32_t table, NodeList& list) {
    uint32_t n = R32(table), p = R32(table + 4);
    std::string row_name, title, blur;
    NodeData row{}, head{}, back{};
    char letter = 0;
    int rows = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = p + 12 * i;
        list.entries.insert(list.entries.end(), {R32(e), R32(e + 4), R32(e + 8)});
        std::string name = kernel::ReadCString(R32(e), 256);
        size_t at = name.find("UI_W");
        if (at == std::string::npos || at + 5 >= name.size() || name.find("_Men_O_VIBRATION") == std::string::npos) continue;
        letter = name[at + 4];
        row = DataOf(R32(e + 8));
    }
    if (!letter) return false;
    std::string prefix = std::string("UI_W") + letter + "_";
    head = row;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = p + 12 * i;
        std::string name = kernel::ReadCString(R32(e), 256);
        size_t at = name.find(prefix);
        if (at == std::string::npos) continue;
        std::string rest = name.substr(at + prefix.size());
        if (rest.rfind("Men_", 0) == 0) {
            // the demo's row is only there with its files (0x2A3890)
            if (rest == "Men_N_PLAY_JADE_EMPIRE_DEMO" && !(CallGuest(ctx, 0x2A3890, {}) & 0xFF)) continue;
            rows++;
        } else if (rest.rfind("Hed_", 0) == 0) {
            head = DataOf(R32(e + 8));
        } else if (rest.find("rectangular_blur") != std::string::npos) {
            blur = rest;
            back = DataOf(R32(e + 8));
        }
    }
    m.page = letter <= '9' ? uint32_t(letter - '0') : uint32_t(letter) - 0x37;
    m.entry = rows;
    list.Add(prefix + "Men_N_NX_ENTRY", row, row.pos[0], l.entry_y, l.entry_size);
    // the pause menu's bottom line says what the buttons do; ours do something else
    std::vector<std::pair<std::string, NodeData>> foot;
    const char* kFoot[][2] = {{"_Spr_A_BUTT", "Spr_A_BUTT"}, {"_Txt_QUIT", "Txt_NX_SELECT"},
                              {"_Spr_B_BUTT", "Spr_B_BUTT"}, {"_Txt_RESUME", "Txt_BACK"}};
    for (uint32_t i = 0; i < n; i++) {
        std::string name = kernel::ReadCString(R32(p + 12 * i), 256);
        for (auto& f : kFoot)
            if (name.find("UI_W0") != std::string::npos && name.size() > std::strlen(f[0]) &&
                name.compare(name.size() - std::strlen(f[0]), std::string::npos, f[0]) == 0)
                foot.push_back({f[1], DataOf(R32(p + 12 * i + 8))});
    }
    for (int page = 0; page < kPages; page++) {
        std::string pre = std::string("UI_W") + kPageLetter[page] + "_";
        if (!blur.empty()) list.Add(pre + blur, back, back.pos[0], back.pos[1], back.size);
        list.Add(pre + "Hed_" + kTitleId[page], head, l.title_x, l.title_y, l.title_size);
        int line = 0;
        for (const Row& r : kRows) {
            if (r.page != page) continue;
            list.Add(pre + (r.action < kReset ? "Men_O_" : "Men_N_") + r.id, row, l.row_x, l.row_y - l.row_step * line++,
                     l.row_size);
        }
        for (auto& [name, d] : foot) list.Add(pre + name, d, d.pos[0], d.pos[1], d.size);
        if (page == kPerformance) list.Add(pre + "Txt_NX_RESTART", row, l.note_x, l.note_y, l.note_size);
    }
    return true;
}

void ReadValues() {
    for (int i = 0; i < kRowCount; i++)
        if (HasValue(i)) Value(i) = uint8_t(host::MenuGet(kRows[i].action));
}

// what the player changed goes to the port at once and into conkerlnr-settings.toml
void TakeValues() {
    bool changed = false;
    for (int i = 0; i < kRowCount; i++) {
        if (!HasValue(i) || Value(i) == host::MenuGet(kRows[i].action)) continue;
        host::MenuSet(kRows[i].action, Value(i));
        changed = true;
    }
    if (changed) host::MenuSave();
}

void Reset(Menu& m) {
    for (int i = 0; i < kRowCount; i++) {
        if (kRows[i].page != kPerformance || !HasValue(i)) continue;
        host::MenuReset(kRows[i].action);
        Value(i) = uint8_t(host::MenuGet(kRows[i].action));
        if (m.widget[i]) static_cast<uint8_t*>(HostPtr(m.widget[i]))[0x40] = Value(i);
    }
    host::MenuSave();
}

// one frame of input while the options page or one of ours is shown; true: the press was ours
bool Input(X86Context& ctx, Menu& m, bool confirm, bool back, uint32_t sound) {
    uint32_t holder = R32(m.scene_ptr);
    if (!m.scene || !holder || R32(holder) != m.scene) return false;
    if (m.level == kNoPage) {
        if (!confirm || Selected(m.scene, m.page) != m.entry) return false;
        m.level = kRoot;
        PlaySound(ctx, sound);
        return true;
    }
    TakeValues();
    if (back) {
        m.level = m.level == kRoot ? int(kNoPage) : int(kRoot);
        PlaySound(ctx, sound);
        return true;
    }
    if (!confirm) return false;
    int at = Selected(m.scene, PageNumber(m.level));
    for (const Row& r : kRows) {
        if (r.page != m.level || at--) continue;
        if (r.opens == kNoPage && r.action != kReset) break;
        if (r.action == kReset) Reset(m);
        else m.level = r.opens;
        PlaySound(ctx, sound);
        break;
    }
    return true;
}

// the row of the shown page with this widget if it has three choices, else -1
int ThreeChoices(uint32_t widget) {
    for (Menu* m : {&g_main, &g_pause}) {
        if (m->level == kNoPage) continue;
        for (int i = 0; i < kRowCount; i++)
            if (kRows[i].third && kRows[i].page == m->level && m->widget[i] == widget) return i;
    }
    return -1;
}

int g_drawn_row = -1, g_drawn_texts = 0;  // the row with three choices being drawn, its texts so far
float g_drawn_x[3];                       // where its choices and the stroke between them went

// a UTF-16 name of the game
std::string WideName(uint32_t p) {
    std::string s;
    for (uint16_t c; s.size() < 128 && (c = kernel::R16(p)) != 0; p += 2) s += char(c);
    return s;
}

}  // namespace

// (scene, model): builds the scene's widgets
X86_FUNC(sub_0024B8F0) {
    uint32_t scene = R32(ctx.esp + 4), table = R32(ctx.esp + 8) + 0x10;
    Menu* m = nullptr;
    for (Menu* k : {&g_main, &g_pause}) {
        uint32_t holder = R32(k->scene_ptr);
        if (holder && R32(holder) == scene) m = k;
    }
    uint32_t old = R32(table);
    NodeList list;
    const Layout& l = m == &g_pause ? kPauseLayout : kMainLayout;
    Prepare();
    if (!m || !old || !AddNodes(ctx, *m, l, old, list)) {
        __imp__sub_0024B8F0(ctx, base);
        return;
    }
    ReadValues();
    W32(g_holder, scene);
    for (int i = 0; i < kRowCount; i++) {
        m->widget[i] = 0;
        if (!HasValue(i)) continue;
        uint32_t args[34] = {g_holder};
        std::strcpy(reinterpret_cast<char*>(args + 1), kRows[i].id);
        args[33] = g_values + uint32_t(i);
        CallGuest(ctx, 0x24EB40, args, 34);
    }
    uint32_t count = uint32_t(list.entries.size() / 3);
    uint32_t own = mem::AllocSystem(16 + count * 12);
    std::memset(HostPtr(own), 0, 16);
    W32(own, count);
    W32(own + 4, own + 16);
    std::memcpy(HostPtr(own + 16), list.entries.data(), count * 12);
    m->scene = scene;
    m->level = kNoPage;
    g_building = m;
    g_layout = &l;
    g_row = -1;
    W32(table, own);
    __imp__sub_0024B8F0(ctx, base);
    W32(table, old);  // the names stay: the widgets keep pointers to them
    g_building = nullptr;
    mem::FreeSystem(own);
}

// array of ecx pointers: the builder makes one with a place for each of its 36 pages (0x24B948), ours are 33 to 36
X86_FUNC(sub_0024F480) {
    if (g_building && ctx.ecx == 36) ctx.ecx = PageNumber(kPages - 1) + 1;
    __imp__sub_0024F480(ctx, base);
}

// text by name: edi and [esp+4] the file, [esp+8] the name, [esp+0xC] takes the text; -1 if there is none
X86_FUNC(sub_003F9CB0) {
    if (g_building) {
        std::string name = WideName(R32(ctx.esp + 8));
        uint32_t text = 0;
        if (name.rfind("NX_", 0) == 0) {
            text = g_zero;  // NX_..._POSITION_X, _POSITION_Y, _SCALE: no correction
            g_row = -1;
            for (int i = 0; i < kRowCount; i++) {
                size_t n = std::strlen(kRows[i].id);
                if (name.compare(0, n, kRows[i].id) || (name.size() > n && name[n] != '_')) continue;
                g_row = i;
                if (name.size() == n) text = g_text[i][0];
            }
            for (size_t i = 0; i < sizeof(kLabels) / sizeof(kLabels[0]); i++)
                if (name == kLabels[i].id) text = g_label[i];
        } else if (g_row >= 0 && (name == "NO" || name == "YES")) {
            text = g_text[g_row][name == "YES" ? 2 : 1];
        } else {
            g_row = -1;
        }
        if (text) {
            W32(R32(ctx.esp + 0xC), text);
            kernel::Return(ctx, 0, 0);
            return;
        }
    }
    __imp__sub_003F9CB0(ctx, base);
}

// makes a row's widget: +0x60 and +0x64 move the first and the second choice
X86_FUNC(sub_00249540) {
    __imp__sub_00249540(ctx, base);
    if (!g_building || g_row < 0) return;
    const Row& r = kRows[g_row];
    kernel::G<float>(ctx.eax + 0x60) = g_layout->column + r.move * g_layout->row_size;
    kernel::G<float>(ctx.eax + 0x64) = g_layout->second;
    if (r.spread != 0) kernel::G<float>(ctx.eax + 0x68) += r.spread * g_layout->row_size;
    g_building->widget[g_row] = ctx.eax;
}

// input of a page's rows (eax: the page, +0x18 its widgets, +0x24 the selected one): right stores 1 in the row's +0x40,
// left 0, with a sound if that is new. A row with three choices goes one on or back instead
X86_FUNC(sub_00249D00) {
    uint32_t list = R32(ctx.eax + 0x18), widget = list ? R32(list + 4 * R32(ctx.eax + 0x24)) : 0;
    int row = widget ? ThreeChoices(widget) : -1;
    if (row < 0) {
        __imp__sub_00249D00(ctx, base);
        return;
    }
    uint8_t at = Value(row), before = at == 0 ? 0 : at == 1 ? 2 : 1;  // the ends make no sound outwards
    uint8_t& shown = kernel::G<uint8_t>(widget + 0x40);
    shown = before;
    __imp__sub_00249D00(ctx, base);
    if (shown != before) at = uint8_t(shown ? at + 1 : at - 1);
    Value(row) = at;
    shown = at != 0;
}

// draws a row (ecx): its name, the first choice, a stroke, the second choice, each with 0x248C10
X86_FUNC(sub_00249620) {
    g_drawn_row = ThreeChoices(ctx.ecx);
    g_drawn_texts = 0;
    if (g_drawn_row >= 0) kernel::G<uint8_t>(ctx.ecx + 0x40) = Value(g_drawn_row) != 0;
    __imp__sub_00249620(ctx, base);
    g_drawn_row = -1;
}

// draws a text: widget, matrix, text, position, size, ?, colour, brightness (all pointers but size)
X86_FUNC(sub_00248C10) {
    int text = g_drawn_row >= 0 ? g_drawn_texts++ : 0;
    if (text < 1 || text > 3) {
        __imp__sub_00248C10(ctx, base);
        return;
    }
    uint32_t args[8];
    for (int i = 0; i < 8; i++) args[i] = R32(ctx.esp + 4 + 4 * i);
    float& x = kernel::G<float>(args[3]);
    float& light = kernel::G<float>(args[7]);
    g_drawn_x[text - 1] = x;
    if (text < 3) {
        __imp__sub_00248C10(ctx, base);
        return;
    }
    constexpr float kNotChosen = 0.3f;
    const int row = g_drawn_row;
    const float chosen = light;
    const bool third = Value(row) == 2;
    if (third) light = kNotChosen;
    __imp__sub_00248C10(ctx, base);
    g_drawn_row = -1;
    x = g_drawn_x[2] + g_drawn_x[1] - g_drawn_x[0];
    light = kNotChosen;
    args[2] = 0x5FBFE0;  // the game's stroke
    CallGuest(ctx, 0x248C10, args, 8);
    x = 2 * g_drawn_x[2] - g_drawn_x[0];
    light = third ? chosen : kNotChosen;
    args[2] = g_text[row][3];
    CallGuest(ctx, 0x248C10, args, 8);
}

// shows a page (edi) of the scene (ecx) this frame: ours instead of the options page
X86_FUNC(sub_0024D090) {
    uint32_t page = ctx.edi;
    // the pause menu's bottom line (0) and controller picture (6) make room for ours
    if (g_pause.level != kNoPage && ctx.ecx == g_pause.scene && (page == 0 || page == 6)) {
        kernel::Return(ctx, ctx.eax, 1);
        return;
    }
    for (Menu* m : {&g_main, &g_pause})
        if (m->level != kNoPage && ctx.ecx == m->scene && page == m->page) ctx.edi = PageNumber(m->level);
    __imp__sub_0024D090(ctx, base);
    ctx.edi = page;
}

// main menu, options page, each frame: pressed buttons in 0x776238, 0x10 confirm, 0x20 back. The original only started
// the demo of the third row
// (game.toml: on_true jumps to its ret)
bool PortOptionsPage(X86Context& ctx, uint8_t*) {
    uint32_t pressed = R32(0x776238);
    if (Input(ctx, g_main, pressed & 0x10, pressed & 0x20, 0x500)) W32(0x776238, pressed & ~0x30u);
    return true;
}

// pause menu, each frame: page in 0x849AF8 (1 = options), pressed buttons in the pad object, 0x100 A, 0x200 B, 0x800 Y
X86_FUNC(sub_00203B50) {
    if (R32(0x849AF8) == 1) {
        uint32_t port = kernel::G<uint8_t>(0x776558);
        uint32_t pad = port < 2 ? R32(R32(0x8470FC + 4 * port) + 8) : 0x75A0B4;
        uint32_t pressed = R32(pad + 8);
        if (Input(ctx, g_pause, pressed & 0x100, pressed & 0xA00, 0xD15)) {
            kernel::Return(ctx, ctx.eax, 0);
            return;
        }
    } else {
        g_pause.level = kNoPage;
    }
    __imp__sub_00203B50(ctx, base);
}
