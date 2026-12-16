#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
// Only to ask the SDL backend for text input while the terminal has the keyboard.
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "misc/cpp/imgui_stdlib.h"

#include "picocalc-sim/devices.h"
#include "picocalc-sim/frontend.h"
#include "picocalc-sim/sim.h"
#include "terminal.h"
#include "ui.h"

namespace {

SDL_Window *window;
SDL_Renderer *renderer;
float content_scale = 1.0f;
// Where the LCD starts below the top of the window, and the menu bar's height when it is shown.
float menu_height, bar_height;
Uint32 dialog_event;

bool show_settings, show_log, show_keys, show_about, show_terminal;
bool ask_erase, boot_key;
// The terminal's character cell, and for each port what it has to send that the firmware has not
// taken yet. The panel shows one port at a time.
float term_char_w, term_line_h;
std::string term_input[PICOCALC_SIM_PORTS];
unsigned term_seen[PICOCALC_SIM_PORTS];
int term_shown = PICOCALC_SIM_PORT_USB;
bool term_select_tab;
const char *const term_tabs[PICOCALC_SIM_PORTS] = {"USB serial", "UART0 (USB-C)", "UART1"};

// A place in a terminal's text: a line, numbered as term_first counts them, and the gap before
// column `col`.
struct term_pos {
    uint64_t line;
    unsigned col;
    bool operator<(const term_pos &o) const { return line != o.line ? line < o.line : col < o.col; }
    bool operator==(const term_pos &o) const { return line == o.line && col == o.col; }
};
// The text selected with the mouse, from `from` up to `to`. A double or triple click selects by
// words or lines, and the word or line first clicked, `anchor_from` to `anchor_to`, stays selected
// whichever way the mouse then drags.
struct term_sel_t {
    term_pos from, to, anchor_from, anchor_to;
    int unit;
    bool dragging;
};
term_sel_t term_sel[PICOCALC_SIM_PORTS];
bool term_typed[PICOCALC_SIM_PORTS];

struct access_point {
    std::string ssid, password;
    bool operator==(const access_point &o) const { return ssid == o.ssid && password == o.password; }
};

enum { FLASH_DEFAULT, FLASH_MEMORY, FLASH_FILE };

// The options the machine reads only as it starts.
struct start_options {
    std::string board, rom, rp2350_rom, flash_file, usbip;
    int flash = FLASH_DEFAULT;
    bool fast = false, trace = false, no_wifi = false;
    std::vector<access_point> aps;
    std::vector<std::string> forwards;

    // Rows left empty are not passed on, so they change nothing.
    bool operator==(const start_options &o) const
    {
        return board == o.board && rom == o.rom && rp2350_rom == o.rp2350_rom && flash == o.flash &&
               flash_file == o.flash_file && usbip == o.usbip && fast == o.fast &&
               trace == o.trace && no_wifi == o.no_wifi && named(aps) == named(o.aps) &&
               filled(forwards) == filled(o.forwards);
    }

    static std::vector<access_point> named(std::vector<access_point> v)
    {
        v.erase(std::remove_if(v.begin(), v.end(), [](const access_point &a) { return a.ssid.empty(); }), v.end());
        return v;
    }

    static std::vector<std::string> filled(std::vector<std::string> v)
    {
        v.erase(std::remove(v.begin(), v.end(), std::string()), v.end());
        return v;
    }
};

start_options pending, applied;

// What picocalc_sim_opts points at; kept apart from pending, so editing a setting never moves a
// string that the machine may still read.
struct {
    std::string board, rom, rp2350_rom, flash, card, shots, wav, usbip;
    std::string aps[16], forwards[16];
} store;

std::deque<std::pair<unsigned, std::string>> log_lines;
unsigned log_seen, start_mark;
bool log_scroll;

// When changed settings are next written to the settings file, or 0.
Uint64 save_at;

enum pick_kind { PICK_UF2, PICK_CARD, PICK_WAV, PICK_ROM, PICK_RP2350_ROM, PICK_FLASH, PICK_SHOTS };
int prompt_kind = -1;
bool ask_path;
std::string prompt_path;

start_options from_opts()
{
    const picocalc_sim_options_t &o = picocalc_sim_opts;
    start_options s;
    if (o.board)
        s.board = o.board;
    if (o.rom_path)
        s.rom = o.rom_path;
    if (o.rp2350_rom_path)
        s.rp2350_rom = o.rp2350_rom_path;
    if (o.flash_path && !strcmp(o.flash_path, "none"))
        s.flash = FLASH_MEMORY;
    else if (o.flash_path) {
        s.flash = FLASH_FILE;
        s.flash_file = o.flash_path;
    }
    if (o.usbip)
        s.usbip = o.usbip;
    s.fast = o.fast;
    s.trace = o.trace;
    s.no_wifi = o.no_wifi;
    for (int i = 0; i < o.wifi_ap_count; i++) {
        const char *ap = o.wifi_aps[i], *colon = strchr(ap, ':');
        if (colon)
            s.aps.push_back({std::string(ap, (size_t)(colon - ap)), colon + 1});
        else
            s.aps.push_back({ap, ""});
    }
    for (int i = 0; i < o.forward_count; i++)
        s.forwards.push_back(o.forwards[i]);
    return s;
}

std::string ap_spec(const access_point &ap)
{
    return ap.password.empty() ? ap.ssid : ap.ssid + ":" + ap.password;
}

void save_soon()
{
    // A slider being dragged changes its setting every frame, so the file waits for it to settle.
    save_at = SDL_GetTicks() + 1000;
}

void remember(const char *key, const char *value)
{
    const char *old = picocalc_sim_settings_get(key);
    if (value ? old && !strcmp(old, value) : !old)
        return;
    picocalc_sim_settings_set(key, value);
    save_soon();
}

void remember_on(const char *key, bool on)
{
    remember(key, on ? "on" : "off");
}

void remember_int(const char *key, int n)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", n);
    remember(key, text);
}

void remember_list(const char *key, const std::vector<std::string> &values)
{
    std::vector<const char *> v;
    for (const std::string &s : values)
        v.push_back(s.c_str());
    picocalc_sim_settings_set_list(key, v.data(), (int)v.size());
    save_soon();
}

// Only what was changed here, so an option given on the command line stays with its own run.
void remember_start_options(const start_options &was, const start_options &now)
{
    if (now.rom != was.rom)
        remember("rom", now.rom.empty() ? nullptr : now.rom.c_str());
    if (now.rp2350_rom != was.rp2350_rom)
        remember("rp2350-rom", now.rp2350_rom.empty() ? nullptr : now.rp2350_rom.c_str());
    if (now.flash != was.flash || now.flash_file != was.flash_file)
        remember("flash", now.flash == FLASH_MEMORY                          ? "none"
                          : now.flash == FLASH_FILE && !now.flash_file.empty() ? now.flash_file.c_str()
                                                                               : nullptr);
    if (now.usbip != was.usbip)
        remember("usbip", now.usbip.empty() ? nullptr : now.usbip.c_str());
    if (now.fast != was.fast)
        remember_on("fast", now.fast);
    if (now.trace != was.trace)
        remember_on("trace", now.trace);
    if (now.no_wifi != was.no_wifi)
        remember_on("no-wifi", now.no_wifi);
    if (!(start_options::named(now.aps) == start_options::named(was.aps))) {
        std::vector<std::string> specs;
        for (const access_point &ap : start_options::named(now.aps))
            specs.push_back(ap_spec(ap));
        remember_list("wifi-ap", specs);
    }
    if (start_options::filled(now.forwards) != start_options::filled(was.forwards))
        remember_list("forward", start_options::filled(now.forwards));
}

void to_opts(const start_options &s)
{
    picocalc_sim_options_t &o = picocalc_sim_opts;
    store.board = s.board;
    o.board = store.board.empty() ? nullptr : store.board.c_str();
    store.rom = s.rom;
    o.rom_path = store.rom.empty() ? nullptr : store.rom.c_str();
    store.rp2350_rom = s.rp2350_rom;
    o.rp2350_rom_path = store.rp2350_rom.empty() ? nullptr : store.rp2350_rom.c_str();
    store.flash = s.flash == FLASH_MEMORY ? "none" : s.flash_file;
    o.flash_path = s.flash == FLASH_DEFAULT || store.flash.empty() ? nullptr : store.flash.c_str();
    store.usbip = s.usbip;
    o.usbip = store.usbip.empty() ? nullptr : store.usbip.c_str();
    // The server is on the far end of the cable, so it needs the cable in.
    if (o.usbip)
        o.usb = true;
    o.fast = s.fast;
    o.trace = s.trace;
    o.no_wifi = s.no_wifi;
    o.wifi_ap_count = 0;
    for (const access_point &ap : s.aps) {
        if (ap.ssid.empty() || o.wifi_ap_count == 16)
            continue;
        std::string &spec = store.aps[o.wifi_ap_count];
        spec = ap_spec(ap);
        o.wifi_aps[o.wifi_ap_count++] = spec.c_str();
    }
    o.forward_count = 0;
    for (const std::string &f : s.forwards) {
        if (f.empty() || o.forward_count == 16)
            continue;
        store.forwards[o.forward_count] = f;
        o.forwards[o.forward_count] = store.forwards[o.forward_count].c_str();
        o.forward_count++;
    }
}

void restart(bool erase)
{
    if (picocalc_sim_machine_starts() > 0) {
        // The launch's one-off steps have happened, so from now on a restart is the power switch:
        // the flash keeps what it holds and a recording is not begun again over the old one.
        picocalc_sim_opts.uf2_path = nullptr;
        picocalc_sim_opts.wav_path = nullptr;
        picocalc_sim_opts.gif_path = nullptr;
    }
    picocalc_sim_opts.erase_flash = erase;
    remember_start_options(applied, pending);
    applied = pending;
    to_opts(applied);
    picocalc_sim_request_restart();
}

// A tooltip that wraps to fit the window it shows in, rather than running off its edge.
void tip(const char *text)
{
    if (!ImGui::BeginItemTooltip())
        return;
    float room = ImGui::GetMainViewport()->Size.x - 4 * ImGui::GetStyle().WindowPadding.x;
    ImGui::PushTextWrapPos(std::max(std::min(ImGui::GetFontSize() * 30, room), ImGui::GetFontSize() * 8));
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/'), *back = strrchr(path, '\\');
    if (back > slash)
        slash = back;
    return slash ? slash + 1 : path;
}

void set_battery()
{
    if (picocalc_sim_machine_running())
        southbridge_set_battery(picocalc_sim_picocalc.sb, (uint8_t)picocalc_sim_opts.battery, picocalc_sim_opts.charging);
}

bool card_in()
{
    return picocalc_sim_machine_running() ? sdcard_present(picocalc_sim_picocalc.sd) : picocalc_sim_opts.card_path != nullptr;
}

void insert_card(const char *path)
{
    // A card swapped under the firmware's cached FAT would be written with the old card's tables.
    if (card_in()) {
        picocalc_sim_log("eject the SD card before inserting another");
        return;
    }
    if (picocalc_sim_machine_running() && !sdcard_insert(picocalc_sim_picocalc.sd, path))
        return;
    store.card = path;
    picocalc_sim_opts.card_path = store.card.c_str();
    remember("card", path);
}

void eject_card()
{
    if (picocalc_sim_machine_running())
        sdcard_eject(picocalc_sim_picocalc.sd);
    picocalc_sim_opts.card_path = nullptr;
    remember("card", "none");
    picocalc_sim_log("SD card ejected");
}

// The UF2 that Reflash writes again: the one given on the command line, or the last one flashed
// here, with its size and time when it was flashed or last seen to change.
struct {
    std::string path;
    Sint64 size = -1;
    SDL_Time mtime = 0;
    // Seen to change at the last check, so it is flashed once a check finds it settled.
    bool changing = false;
    Uint64 next_check = 0;
} reload;

bool file_stamp(const char *path, Sint64 *size, SDL_Time *mtime)
{
    SDL_PathInfo info;
    if (!SDL_GetPathInfo(path, &info) || info.type != SDL_PATHTYPE_FILE)
        return false;
    *size = (Sint64)info.size;
    *mtime = info.modify_time;
    return true;
}

void remember_uf2(const std::string &path)
{
    reload.path = path;
    reload.changing = false;
    file_stamp(path.c_str(), &reload.size, &reload.mtime);
}

bool flash_uf2(const char *path, char *why = nullptr, size_t whylen = 0)
{
    char err[256];
    if (!picocalc_sim_machine_running())
        snprintf(err, sizeof(err), "the machine is not running, so %s cannot be flashed", path);
    else if (picocalc_sim_flash_uf2(path, err, sizeof(err))) {
        picocalc_sim_log("flashing %s", path);
        remember_uf2(std::string(path));
        return true;
    }
    picocalc_sim_log("%s", err);
    if (why)
        snprintf(why, whylen, "%s", err);
    return false;
}

void record(const char *path)
{
    if (picocalc_sim_machine_running() && picocalc_audio_record(picocalc_sim_picocalc.audio, path)) {
        store.wav = path;
        picocalc_sim_log("recording the sound to %s", path);
    }
}

void stop_recording()
{
    picocalc_audio_close(picocalc_sim_picocalc.audio);
    picocalc_sim_log("saved %s", store.wav.c_str());
}

void set_shots(const char *dir)
{
    store.shots = dir;
    picocalc_sim_opts.screenshot_dir = store.shots.c_str();
}

void choose_shots(const char *dir)
{
    set_shots(dir);
    remember("screenshot-dir", dir);
}

// What the last screenshot or copy came to, shown over the LCD until `until`.
struct {
    bool ok;
    std::string title, path;
    Uint64 until;
} shot_note;

// The GIF being recorded, or the last one.
std::string gif_path;

// The LCD's image on the clipboard, in the formats it is offered in.
struct clip_image {
    uint8_t *png, *bmp;
    size_t png_len, bmp_len;
};

const void *clip_data(void *userdata, const char *mime_type, size_t *size)
{
    const clip_image *c = (const clip_image *)userdata;
    bool png = !strcmp(mime_type, "image/png");
    *size = png ? c->png_len : c->bmp_len;
    return png ? c->png : c->bmp;
}

void clip_free(void *userdata)
{
    clip_image *c = (clip_image *)userdata;
    free(c->png);
    free(c->bmp);
    delete c;
}

void chose(int kind, const char *path)
{
    switch (kind) {
    case PICK_UF2: flash_uf2(path); break;
    case PICK_CARD: insert_card(path); break;
    case PICK_WAV: record(path); break;
    case PICK_ROM: pending.rom = path; break;
    case PICK_RP2350_ROM: pending.rp2350_rom = path; break;
    case PICK_FLASH:
        pending.flash = FLASH_FILE;
        pending.flash_file = path;
        break;
    case PICK_SHOTS: choose_shots(path); break;
    }
}

// SDL may call this on another thread, so the answer goes back through the event queue.
void SDLCALL dialog_done(void *kind, const char *const *files, int filter)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = dialog_event;
    e.user.code = (Sint32)(intptr_t)kind;
    if (!files)
        e.user.data2 = (void *)1;
    else if (files[0])
        e.user.data1 = SDL_strdup(files[0]);
    SDL_PushEvent(&e);
}

const char *pick_title(int kind)
{
    switch (kind) {
    case PICK_UF2: return "UF2 or ELF file to flash";
    case PICK_CARD: return "SD card image to insert";
    case PICK_WAV: return "WAV file to record to";
    case PICK_ROM: return "RP2040 boot ROM (b2.elf or a 16 KB image)";
    case PICK_RP2350_ROM: return "RP2350 boot ROM (bootrom-combined.bin)";
    case PICK_FLASH: return "Flash image";
    case PICK_SHOTS: return "Folder for screenshots";
    }
    return "";
}

// The file choices made in Settings, whose dialogs and prompts belong to its window.
bool settings_pick(int kind)
{
    return kind == PICK_ROM || kind == PICK_RP2350_ROM || kind == PICK_FLASH || kind == PICK_SHOTS;
}

SDL_Window *dialog_parent(int kind);

void pick(int kind)
{
    static const SDL_DialogFileFilter uf2[] = {{"UF2 or ELF firmware", "uf2;elf"}, {"All files", "*"}};
    static const SDL_DialogFileFilter card[] = {{"SD card images", "img;bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter wav[] = {{"WAV audio", "wav"}};
    static const SDL_DialogFileFilter rom[] = {{"RP2040 boot ROM", "elf;bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter rom2350[] = {{"RP2350 boot ROM", "bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter flash[] = {{"Flash images", "flash;bin"}, {"All files", "*"}};
    void *ud = (void *)(intptr_t)kind;
    SDL_Window *parent = dialog_parent(kind);
    switch (kind) {
    case PICK_UF2: SDL_ShowOpenFileDialog(dialog_done, ud, parent, uf2, 2, nullptr, false); break;
    case PICK_CARD: SDL_ShowOpenFileDialog(dialog_done, ud, parent, card, 2, picocalc_sim_opts.card_path, false); break;
    case PICK_WAV: SDL_ShowSaveFileDialog(dialog_done, ud, parent, wav, 1, nullptr); break;
    case PICK_ROM:
        SDL_ShowOpenFileDialog(dialog_done, ud, parent, rom, 2, pending.rom.empty() ? nullptr : pending.rom.c_str(),
                               false);
        break;
    case PICK_RP2350_ROM:
        SDL_ShowOpenFileDialog(dialog_done, ud, parent, rom2350, 2,
                               pending.rp2350_rom.empty() ? nullptr : pending.rp2350_rom.c_str(), false);
        break;
    case PICK_FLASH:
        SDL_ShowSaveFileDialog(dialog_done, ud, parent, flash, 2,
                               pending.flash_file.empty() ? nullptr : pending.flash_file.c_str());
        break;
    case PICK_SHOTS: SDL_ShowOpenFolderDialog(dialog_done, ud, parent, picocalc_sim_opts.screenshot_dir, false); break;
    }
}

void poll_log()
{
    char line[512];
    for (unsigned n = picocalc_sim_log_count(); log_seen != n; log_seen++) {
        if (!picocalc_sim_log_line(log_seen, line, sizeof(line)))
            continue;
        log_lines.emplace_back(log_seen, line);
        if (log_lines.size() > 1000)
            log_lines.pop_front();
        log_scroll = true;
    }
}

const char *machine_status()
{
    static char text[64];
    if (!picocalc_sim_machine_running())
        return "not running";
    switch (picocalc_sim_state()) {
    case PICOCALC_SIM_HALTED: return "halted";
    case PICOCALC_SIM_BOOTSEL: return "BOOTSEL";
    case PICOCALC_SIM_POWERED_OFF: return "off";
    case PICOCALC_SIM_RUNNING: break;
    }
    if (picocalc_sim_debugger_halted())
        return "halted by GDB";
    if (picocalc_sim_speed() < 0.95) {
        snprintf(text, sizeof(text), "%.0f%% speed", picocalc_sim_speed() * 100);
        return text;
    }
    return "";
}

// The terminal sits beside the LCD, the window widening to make room, rather than over it.
float terminal_width()
{
    if (!show_terminal || picocalc_sim_opts.screen_only)
        return 0;
    const ImGuiStyle &st = ImGui::GetStyle();
    return term_char_w * TERM_COLS + st.ScrollbarSize + 2 * (st.WindowPadding.x + st.ChildBorderSize) + 2;
}

// The USB serial port stays open while the panel is shown, whichever port it shows, so that
// switching to a UART does not hang up on the firmware.
void set_terminal(int port)
{
    bool on = port != PICOCALC_SIM_PORT_NONE, was = show_terminal;
    if (on) {
        term_select_tab = port != term_shown;
        term_shown = port;
    }
    show_terminal = on;
    picocalc_sim_opts.terminal = port;
    remember("terminal", picocalc_sim_port_name(port));
    if (on != was) {
        picocalc_sim_usb_serial_attach(PICOCALC_SIM_TERMINAL_WINDOW, on);
        ui_fit_window(picocalc_sim_opts.scale);
    }
}

// Typing clears the selection and scrolls to the end, as in most terminal programs.
void term_send(const char *s, size_t n)
{
    term_input[term_shown].append(s, n);
    term_sel[term_shown] = term_sel_t{};
    term_typed[term_shown] = true;
}

// A paste ends lines with Enter, as typing them would.
void term_paste(const char *clip)
{
    for (const char *p = clip ? clip : ""; *p; p++) {
        if (*p == '\r' && p[1] == '\n')
            continue;
        char c = *p == '\n' ? '\r' : *p;
        term_send(&c, 1);
    }
}

bool term_wraps(const term_cell_t *l)
{
    return l[TERM_COLS - 1].attr & TERM_WRAPPED;
}

// A double click on a path or web address selects all of it, so only spaces, quotes, brackets and
// a few separators end a word.
bool term_word_char(char c)
{
    return c != ' ' && !strchr("\"'`()[]{}<>|,;", c);
}

bool term_has_selection(const term_sel_t &s)
{
    return !(s.from == s.to);
}

// The terminal holds the lock. A selection reaching back past the lines kept loses that part, and
// one wholly gone, as after a clear, is dropped.
void term_keep(term_t *t, term_sel_t &s)
{
    term_pos top = {term_first(t), 0};
    if (s.to < top || s.anchor_to < top) {
        s = term_sel_t{};
        return;
    }
    s.from = std::max(s.from, top);
    s.anchor_from = std::max(s.anchor_from, top);
}

// The terminal holds the lock. Lines the terminal wrapped are joined again, and the blanks after
// the end of a line's text are left out.
std::string term_text(term_t *t, term_pos from, term_pos to)
{
    std::string text;
    uint64_t first = term_first(t);
    for (uint64_t line = from.line; line <= to.line; line++) {
        const term_cell_t *l = term_line(t, (unsigned)(line - first));
        unsigned a = line == from.line ? from.col : 0, b = line == to.line ? to.col : TERM_COLS;
        bool joined = b == TERM_COLS && term_wraps(l);
        unsigned end = TERM_COLS;
        while (!joined && end > a && l[end - 1].ch == ' ')
            end--;
        for (unsigned x = a; x < std::min(b, end); x++)
            text += l[x].ch;
        if (line < to.line && !joined)
            text += '\n';
    }
    return text;
}

// Copies the selection, or everything the terminal holds when nothing is selected or `all` is set.
void term_copy(bool all)
{
    term_t *t = term_port(term_shown);
    term_sel_t &s = term_sel[term_shown];
    std::string text;
    term_lock(t);
    term_keep(t, s);
    if (all || !term_has_selection(s)) {
        uint64_t first = term_first(t);
        text = term_text(t, {first, 0}, {first + term_count(t) - 1, TERM_COLS});
        while (!text.empty() && text.back() == '\n')
            text.pop_back();
        if (!text.empty())
            text += '\n';
    } else {
        text = term_text(t, s.from, s.to);
    }
    term_unlock(t);
    ImGui::SetClipboardText(text.c_str());
}

void term_select_all()
{
    term_t *t = term_port(term_shown);
    term_lock(t);
    uint64_t first = term_first(t);
    term_pos from = {first, 0}, to = {first + term_count(t) - 1, TERM_COLS};
    term_unlock(t);
    term_sel[term_shown] = term_sel_t{from, to, from, to, 1, false};
}

// The terminal holds the lock. The word, or the whole of a line the terminal wrapped onto several,
// around a cell; for selecting by characters, the gap itself.
void term_unit(term_t *t, unsigned i, unsigned col, int unit, term_pos *from, term_pos *to)
{
    uint64_t first = term_first(t);
    unsigned n = term_count(t);
    if (unit == 1) {
        *from = *to = {first + i, col};
    } else if (unit == 2) {
        const term_cell_t *l = term_line(t, i);
        char c = l[col].ch;
        bool word = term_word_char(c);
        // Spaces select as a run; any other separator alone.
        auto same = [&](unsigned x) { return word ? term_word_char(l[x].ch) : c == ' ' && l[x].ch == ' '; };
        unsigned a = col, b = col + 1;
        while (a > 0 && same(a - 1))
            a--;
        while (b < TERM_COLS && same(b))
            b++;
        *from = {first + i, a};
        *to = {first + i, b};
    } else {
        unsigned a = i, b = i;
        while (a > 0 && term_wraps(term_line(t, a - 1)))
            a--;
        while (b + 1 < n && term_wraps(term_line(t, b)))
            b++;
        *from = {first + a, 0};
        *to = {first + b, TERM_COLS};
    }
}

// The terminal holds the lock. The line under the mouse, and the gap nearest it when selecting by
// characters or else the cell it is over, kept within the text.
void term_hit(term_t *t, ImVec2 origin, int unit, unsigned *line, unsigned *col)
{
    ImVec2 m = ImGui::GetMousePos();
    unsigned n = term_count(t), last_col = unit == 1 ? TERM_COLS : TERM_COLS - 1;
    float y = std::floor((m.y - origin.y) / term_line_h), x = (m.x - origin.x) / term_char_w;
    if (y < 0) {
        *line = 0, *col = 0;
    } else if (y >= n) {
        *line = n - 1, *col = last_col;
    } else {
        *line = (unsigned)y;
        *col = (unsigned)std::clamp(unit == 1 ? std::round(x) : std::floor(x), 0.0f, (float)last_col);
    }
}

// The terminal holds the lock, and the last item is the button over its text, whose top left is
// `origin`. Returns the selection when a drag has just ended, for X11's primary selection.
std::string term_mouse(term_t *t, term_sel_t &s, ImVec2 origin)
{
    ImGuiIO &io = ImGui::GetIO();
    unsigned line, col;
    if (ImGui::IsItemActivated()) {
        bool extend = io.KeyShift && term_has_selection(s);
        s.unit = extend ? 1 : (ImGui::GetMouseClickedCount(ImGuiMouseButton_Left) - 1) % 3 + 1;
        if (!extend) {
            term_hit(t, origin, s.unit, &line, &col);
            term_unit(t, line, col, s.unit, &s.anchor_from, &s.anchor_to);
        }
        s.dragging = true;
    }
    if (!s.dragging)
        return "";
    if (!ImGui::IsItemActive()) {
        s.dragging = false;
        return term_has_selection(s) ? term_text(t, s.from, s.to) : "";
    }
    // Holding the mouse above or below the text scrolls it, faster the further away.
    float top = ImGui::GetWindowPos().y, bottom = top + ImGui::GetWindowHeight();
    float beyond = io.MousePos.y < top ? io.MousePos.y - top : io.MousePos.y > bottom ? io.MousePos.y - bottom : 0;
    if (beyond != 0)
        ImGui::SetScrollY(ImGui::GetScrollY() + beyond * 10 * io.DeltaTime);
    term_pos a, b;
    term_hit(t, origin, s.unit, &line, &col);
    term_unit(t, line, col, s.unit, &a, &b);
    s.from = std::min(s.anchor_from, a);
    s.to = std::max(s.anchor_to, b);
    return "";
}

void term_keys()
{
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextFrameWantCaptureKeyboard(true);
    ImGui::GetCurrentContext()->PlatformImeData.WantTextInput = true;
    bool ctrl = io.KeyCtrl && !io.KeyAlt;
    if (ctrl && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_V)) {
        term_paste(ImGui::GetClipboardText());
        return;
    }
    // Ctrl+C itself always reaches the firmware, which may use it to stop a running program.
    if (ctrl && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_C)) {
        term_copy(false);
        return;
    }
    static const struct {
        ImGuiKey key;
        int code;
    } special[] = {
        {ImGuiKey_Enter, '\r'},       {ImGuiKey_KeypadEnter, '\r'},     {ImGuiKey_Backspace, 0x7f},
        {ImGuiKey_Tab, '\t'},         {ImGuiKey_Escape, 0x1b},          {ImGuiKey_UpArrow, TERM_KEY_UP},
        {ImGuiKey_DownArrow, TERM_KEY_DOWN}, {ImGuiKey_RightArrow, TERM_KEY_RIGHT},
        {ImGuiKey_LeftArrow, TERM_KEY_LEFT}, {ImGuiKey_Home, TERM_KEY_HOME},
        {ImGuiKey_End, TERM_KEY_END},  {ImGuiKey_Insert, TERM_KEY_INSERT}, {ImGuiKey_Delete, TERM_KEY_DELETE},
        {ImGuiKey_PageUp, TERM_KEY_PAGE_UP}, {ImGuiKey_PageDown, TERM_KEY_PAGE_DOWN},
    };
    uint8_t buf[8];
    for (const auto &k : special)
        if (ImGui::IsKeyPressed(k.key))
            term_send((const char *)buf, term_key_bytes(k.code, false, buf, sizeof(buf)));
    if (ctrl) {
        // Ctrl with a letter, or with [ \ ] for Esc, FS and GS, is a control code; the OS sends no
        // text for it.
        for (int k = ImGuiKey_A; k <= ImGuiKey_Z; k++)
            if (ImGui::IsKeyPressed((ImGuiKey)k))
                term_send((const char *)buf, term_key_bytes('a' + (k - ImGuiKey_A), true, buf, sizeof(buf)));
        static const struct {
            ImGuiKey key;
            int ch;
        } punct[] = {{ImGuiKey_LeftBracket, '['}, {ImGuiKey_Backslash, '\\'}, {ImGuiKey_RightBracket, ']'}};
        for (const auto &p : punct)
            if (ImGui::IsKeyPressed(p.key))
                term_send((const char *)buf, term_key_bytes(p.ch, true, buf, sizeof(buf)));
        return;
    }
    for (int i = 0; i < io.InputQueueCharacters.Size; i++) {
        unsigned c = io.InputQueueCharacters[i];
        char u[4];
        int n = 0;
        if (c < 0x20 || c == 0x7f)
            continue;
        if (c < 0x80) {
            u[n++] = (char)c;
        } else if (c < 0x800) {
            u[n++] = (char)(0xc0 | c >> 6);
            u[n++] = (char)(0x80 | (c & 0x3f));
        } else {
            u[n++] = (char)(0xe0 | c >> 12);
            u[n++] = (char)(0x80 | ((c >> 6) & 0x3f));
            u[n++] = (char)(0x80 | (c & 0x3f));
        }
        term_send(u, (size_t)n);
    }
}

// The 16 ANSI colours, as xterm shows them.
ImU32 term_colour(uint8_t c, bool fg)
{
    static const ImU32 palette[16] = {
        IM_COL32(0, 0, 0, 255),       IM_COL32(205, 0, 0, 255),     IM_COL32(0, 205, 0, 255),
        IM_COL32(205, 205, 0, 255),   IM_COL32(0, 0, 238, 255),     IM_COL32(205, 0, 205, 255),
        IM_COL32(0, 205, 205, 255),   IM_COL32(229, 229, 229, 255), IM_COL32(127, 127, 127, 255),
        IM_COL32(255, 0, 0, 255),     IM_COL32(0, 255, 0, 255),     IM_COL32(255, 255, 0, 255),
        IM_COL32(92, 92, 255, 255),   IM_COL32(255, 0, 255, 255),   IM_COL32(0, 255, 255, 255),
        IM_COL32(255, 255, 255, 255),
    };
    if (c == TERM_DEFAULT)
        return fg ? IM_COL32(204, 204, 204, 255) : IM_COL32(12, 12, 12, 255);
    return palette[c & 15];
}

// Columns sel_from up to sel_to are selected.
void term_draw_line(ImDrawList *dl, ImVec2 at, const term_cell_t *l, int cursor_col, unsigned sel_from,
                    unsigned sel_to)
{
    auto selected = [&](unsigned x) { return x >= sel_from && x < sel_to; };
    for (unsigned x = 0; x < TERM_COLS;) {
        const term_cell_t &c = l[x];
        unsigned end = x + 1;
        while (end < TERM_COLS && l[end].fg == c.fg && l[end].bg == c.bg && l[end].attr == c.attr &&
               selected(end) == selected(x))
            end++;
        uint8_t fgc = c.fg, bgc = c.bg;
        // Bold brightens the eight basic colours, as most terminals show it.
        if ((c.attr & TERM_BOLD) && fgc < 8)
            fgc += 8;
        ImU32 fg = term_colour(fgc, true), bg = term_colour(bgc, false);
        if (c.attr & TERM_INVERSE)
            std::swap(fg, bg);
        if (selected(x))
            bg = IM_COL32(38, 79, 120, 255);
        ImVec2 a(at.x + x * term_char_w, at.y), b(at.x + end * term_char_w, at.y + term_line_h);
        if (bg != term_colour(TERM_DEFAULT, false))
            dl->AddRectFilled(a, b, bg);
        char text[TERM_COLS + 1];
        for (unsigned i = x; i < end; i++)
            text[i - x] = l[i].ch;
        dl->AddText(a, fg, text, text + (end - x));
        if (c.attr & TERM_UNDERLINE)
            dl->AddLine(ImVec2(a.x, b.y - 1), ImVec2(b.x, b.y - 1), fg);
        x = end;
    }
    if (cursor_col >= 0) {
        ImVec2 a(at.x + cursor_col * term_char_w, at.y);
        dl->AddRectFilled(a, ImVec2(a.x + term_char_w, a.y + term_line_h), IM_COL32(204, 204, 204, 160));
    }
}

const char *term_status(bool *unplugged)
{
    static char text[200];
    char product[128];
    *unplugged = false;
    if (!picocalc_sim_machine_running())
        return "The machine is stopped.";
    switch (picocalc_sim_usb_serial_state(product, sizeof(product))) {
    case PICOCALC_SIM_USB_SERIAL_UNPLUGGED:
        *unplugged = true;
        return "The USB cable is unplugged.";
    case PICOCALC_SIM_USB_SERIAL_NO_DEVICE: return "Waiting for the firmware's USB device...";
    case PICOCALC_SIM_USB_SERIAL_FAILED: return "The host could not enumerate the USB device.";
    case PICOCALC_SIM_USB_SERIAL_NO_PORT: snprintf(text, sizeof(text), "%s has no USB serial port.", product); break;
    case PICOCALC_SIM_USB_SERIAL_CLOSED: snprintf(text, sizeof(text), "Opening %s's serial port...", product); break;
    case PICOCALC_SIM_USB_SERIAL_EXPORTED:
        snprintf(text, sizeof(text), "%s is exported over USB/IP, so its serial port is the computer's.", product);
        break;
    default: snprintf(text, sizeof(text), "%s: serial port open", product); break;
    }
    return text;
}

// The divisors give a rate a little off the one asked for, so the standard rate it is close to is
// what a terminal would be set to.
unsigned nominal_baud(unsigned baud)
{
    static const unsigned rates[] = {300,   600,   1200,   2400,   4800,   9600,   14400,  19200,  28800,
                                     38400, 57600, 115200, 230400, 460800, 921600, 1000000, 1500000, 3000000};
    for (unsigned r : rates)
        if (baud > r - r / 50 && baud < r + r / 50)
            return r;
    return baud;
}

const char *uart_status(int uart)
{
    static char text[120];
    unsigned baud;
    char format[4];
    if (!picocalc_sim_machine_running())
        return "The machine is stopped.";
    if (picocalc_sim_uart_config(uart, &baud, format))
        snprintf(text, sizeof(text), "UART%d at %u baud, %s", uart, nominal_baud(baud), format);
    else
        snprintf(text, sizeof(text), "UART%d is not enabled by the firmware.", uart);
    return text;
}

void port_tabs()
{
    if (!ImGui::BeginTabBar("ports"))
        return;
    for (int p = 0; p < PICOCALC_SIM_PORTS; p++) {
        ImGuiTabItemFlags f = term_select_tab && p == term_shown ? ImGuiTabItemFlags_SetSelected : 0;
        if (ImGui::BeginTabItem(term_tabs[p], nullptr, f)) {
            // A tab chosen from the menu may take a frame to become the selected one.
            if (!term_select_tab && p != term_shown)
                set_terminal(p);
            ImGui::EndTabItem();
        }
    }
    term_select_tab = false;
    ImGui::EndTabBar();
}

void terminal_panel()
{
    ImGuiViewport *vp = ImGui::GetMainViewport();
    float w = terminal_width();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x - w, vp->Pos.y + menu_height));
    ImGui::SetNextWindowSize(ImVec2(w, vp->Size.y - menu_height));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar;
    if (!ImGui::Begin("Terminal", nullptr, flags)) {
        ImGui::End();
        return;
    }
    bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    port_tabs();
    bool unplugged = false;
    const char *status = term_shown == PICOCALC_SIM_PORT_USB ? term_status(&unplugged)
                                                             : uart_status(term_shown - PICOCALC_SIM_PORT_UART0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(status);
    if (unplugged && picocalc_sim_machine_running()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Plug in")) {
            picocalc_sim_opts.usb = true;
            picocalc_sim_usb_plug(true);
            remember_on("usb", true);
        }
    }
    const ImGuiStyle &st = ImGui::GetStyle();
    const char *const buttons[] = {"Paste", "Copy", "Clear", "Close"};
    float bw = 0;
    for (const char *b : buttons)
        bw += ImGui::CalcTextSize(b).x + st.FramePadding.x * 2 + st.ItemSpacing.x;
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - st.WindowPadding.x - bw + st.ItemSpacing.x));
    if (ImGui::SmallButton("Paste"))
        term_paste(ImGui::GetClipboardText());
    tip("Send the clipboard, each line ended with Enter (Ctrl+Shift+V)");
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy"))
        term_copy(true);
    tip("Copy everything the terminal holds. To copy part of it, select it with the mouse and press "
        "Ctrl+Shift+C, or right-click it.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear"))
        term_clear(term_port(term_shown));
    ImGui::SameLine();
    if (ImGui::SmallButton("Close"))
        set_terminal(PICOCALC_SIM_PORT_NONE);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, term_colour(TERM_DEFAULT, false));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    // Each port's screen keeps its own scroll position.
    ImGui::PushID(term_shown);
    ImGui::BeginChild("screen", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNav);
    bool follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - term_line_h;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // The cursor blinks while the terminal has the keyboard, and shows steadily otherwise.
    bool blink_on = !focused || std::fmod(ImGui::GetTime(), 1.0) < 0.6;
    term_t *t = term_port(term_shown);
    term_sel_t &sel = term_sel[term_shown];
    term_lock(t);
    term_keep(t, sel);
    unsigned n = term_count(t), gen = term_generation(t), cl, cc;
    uint64_t first = term_first(t);
    bool cursor_shown;
    term_cursor(t, &cl, &cc, &cursor_shown);
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGuiListClipper clip;
    clip.Begin((int)n, term_line_h);
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
            ImVec2 at = ImGui::GetCursorScreenPos();
            bool here = cursor_shown && blink_on && (unsigned)i == cl;
            uint64_t line = first + (unsigned)i;
            unsigned sel_from = 0, sel_to = 0;
            if (term_has_selection(sel) && line >= sel.from.line && line <= sel.to.line) {
                sel_from = line == sel.from.line ? sel.from.col : 0;
                sel_to = line == sel.to.line ? sel.to.col : TERM_COLS;
            }
            term_draw_line(dl, at, term_line(t, (unsigned)i), here ? (int)cc : -1, sel_from, sel_to);
            ImGui::Dummy(ImVec2(term_char_w * TERM_COLS, term_line_h));
        }
    // One button over all the text takes the mouse, so a drag keeps selecting outside the window.
    ImGui::SetCursorScreenPos(origin);
    ImGui::InvisibleButton("text", ImVec2(term_char_w * TERM_COLS, n * term_line_h));
    std::string dragged = term_mouse(t, sel, origin);
    bool menu = ImGui::IsItemHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    bool middle = ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Middle);
    term_unlock(t);
    if (!dragged.empty())
        SDL_SetPrimarySelectionText(dragged.c_str());
    // A middle click types the last text selected, as on X11.
    if (middle) {
        char *primary = SDL_GetPrimarySelectionText();
        term_paste(primary);
        SDL_free(primary);
    }
    if (menu)
        ImGui::OpenPopup("text menu");
    if (ImGui::BeginPopup("text menu")) {
        if (ImGui::MenuItem("Copy", "Ctrl+Shift+C", false, term_has_selection(sel)))
            term_copy(false);
        if (ImGui::MenuItem("Copy all"))
            term_copy(true);
        if (ImGui::MenuItem("Paste", "Ctrl+Shift+V"))
            term_paste(ImGui::GetClipboardText());
        if (ImGui::MenuItem("Select all"))
            term_select_all();
        ImGui::EndPopup();
    }
    // The text stays still under a drag that is selecting, rather than scrolling away from it.
    if (term_typed[term_shown] ||
        (gen != term_seen[term_shown] && follow && !(sel.dragging && term_has_selection(sel))))
        ImGui::SetScrollHereY(1.0f);
    term_typed[term_shown] = false;
    term_seen[term_shown] = gen;
    ImGui::EndChild();
    ImGui::PopID();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    if (focused)
        term_keys();
    ImGui::End();

    // What the firmware could not take yet goes at the next frame, in order.
    for (int p = 0; p < PICOCALC_SIM_PORTS; p++) {
        std::string &in = term_input[p];
        if (in.empty())
            continue;
        size_t sent = term_port_send(p, (const uint8_t *)in.data(), in.size());
        if (sent)
            in.erase(0, sent);
        else if (p == PICOCALC_SIM_PORT_USB ? !picocalc_sim_usb_serial_is_open() : !picocalc_sim_machine_running())
            in.clear();
    }
}

void set_screen_only(bool on)
{
    picocalc_sim_opts.screen_only = on;
    remember_on("screen-only", on);
    ui_fit_window(picocalc_sim_opts.scale);
}

// The menus, in the menu bar or, with the window showing the screen only, in a right-click popup.
void menus()
{
    bool running = picocalc_sim_machine_running();
    if (ImGui::BeginMenu("Machine")) {
        if (ImGui::MenuItem("Restart (power cycle)"))
            restart(false);
        tip("Switch off and on again, with any changed settings");
        if (ImGui::MenuItem("Restart + F1")) {
            boot_key = true;
            restart(false);
        }
        tip("Power cycle with F1 held for the first 3 seconds, which a boot loader takes as the "
            "request for its menu");
        if (ImGui::MenuItem("Push RESET btn (F12)", nullptr, false, running)) {
            picocalc_sim_bootsel_button(false);
            picocalc_sim_reboot("reset button");
        }
        if (ImGui::MenuItem("Push BOOTSEL btn (Shift+F12)", nullptr, false, running)) {
            picocalc_sim_bootsel_button(true);
            picocalc_sim_reboot("reset button");
        }
        bool off = picocalc_sim_state() == PICOCALC_SIM_POWERED_OFF;
        if (ImGui::MenuItem(off ? "Power ON###power" : "Power OFF###power", nullptr, false, running)) {
            if (off)
                picocalc_sim_power_button();
            else
                southbridge_power_off(picocalc_sim_picocalc.sb, "power button");
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Flash UF2 or ELF...", nullptr, false, running))
            pick(PICK_UF2);
        tip("Writes a UF2 into flash as the BOOTSEL drive would, or an ELF file's contents as picotool "
            "would, then resets; with a boot ROM's drive mounted on the USB cable, copies it onto that "
            "drive for the ROM to write");
        std::string again = reload.path.empty() ? std::string("Flash again###again")
                                                : "Flash " + std::string(base_name(reload.path.c_str())) +
                                                      " again###again";
        if (ImGui::MenuItem(again.c_str(), "Ctrl+F12", false, running && !reload.path.empty()))
            ui_reflash();
        tip("Flashes the UF2 given on the command line, or the last one flashed, again from its file, "
            "as after rebuilding it");
        if (ImGui::MenuItem("Flash it again when it changes", nullptr, &picocalc_sim_opts.watch))
            remember_on("watch", picocalc_sim_opts.watch);
        tip("Looks at the file twice a second, and flashes it once a build has finished rewriting it");
        if (ImGui::MenuItem("Erase flash and restart..."))
            ask_erase = true;
        ImGui::Separator();
        ImGui::MenuItem("Settings...", nullptr, &show_settings);
        ImGui::Separator();
        if (ImGui::MenuItem("Quit"))
            picocalc_sim_request_quit(0);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("SD card")) {
        if (card_in()) {
            ImGui::TextDisabled("%s", picocalc_sim_opts.card_path ? base_name(picocalc_sim_opts.card_path) : "card inserted");
            if (ImGui::MenuItem("Eject"))
                eject_card();
        } else if (ImGui::MenuItem("Insert image...")) {
            pick(PICK_CARD);
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Sound")) {
        if (ImGui::MenuItem("Mute", nullptr, &picocalc_sim_opts.mute))
            remember_on("mute", picocalc_sim_opts.mute);
        ImGui::SetNextItemWidth(120 * content_scale);
        if (ImGui::SliderInt("Volume", &picocalc_sim_opts.volume, 0, 100, "%d%%"))
            remember_int("volume", picocalc_sim_opts.volume);
        ImGui::Separator();
        if (running && picocalc_audio_recording(picocalc_sim_picocalc.audio)) {
            if (ImGui::MenuItem("Stop recording"))
                stop_recording();
        } else if (ImGui::MenuItem("Record to WAV...", nullptr, false, running)) {
            pick(PICK_WAV);
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        for (int half = 2; half <= 8; half++) {
            float n = half / 2.0f;
            char label[16];
            snprintf(label, sizeof(label), "%gx", n);
            if (ImGui::MenuItem(label, nullptr, std::fabs(picocalc_sim_opts.scale - n) < 0.001f)) {
                picocalc_sim_opts.scale = n;
                ui_fit_window(n);
                char text[16];
                snprintf(text, sizeof(text), "%g", n);
                remember("scale", text);
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Screenshot", "F11", false, running))
            ui_screenshot();
        if (ImGui::MenuItem("Copy screen", "Shift+F11", false, running))
            ui_copy_screen();
        bool recording = running && picocalc_gif_recording();
        if (ImGui::MenuItem(recording ? "Stop recording GIF" : "Record GIF", "Ctrl+Shift+F11", false, running || recording))
            ui_record_gif();
        tip("Records the LCD into the screenshot folder as an animated GIF, at the PicoCalc's own pace");
        if (ImGui::MenuItem("Screen only", "Ctrl+F11", picocalc_sim_opts.screen_only))
            set_screen_only(!picocalc_sim_opts.screen_only);
        tip("Leaves out the menu bar and the terminal; a right-click on the screen brings the menus back");
        if (ImGui::MenuItem("Always on top", nullptr, &picocalc_sim_opts.always_on_top)) {
            SDL_SetWindowAlwaysOnTop(window, picocalc_sim_opts.always_on_top);
            remember_on("always-on-top", picocalc_sim_opts.always_on_top);
        }
        ImGui::Separator();
        ImGui::MenuItem("Log", nullptr, &show_log);
        if (ImGui::BeginMenu("Terminal")) {
            static const char *const items[PICOCALC_SIM_PORTS] = {"USB serial port", "UART0 (USB-C port)", "UART1"};
            for (int p = 0; p < PICOCALC_SIM_PORTS; p++) {
                bool shown = show_terminal && term_shown == p;
                if (ImGui::MenuItem(items[p], nullptr, shown))
                    set_terminal(shown ? PICOCALC_SIM_PORT_NONE : p);
            }
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("Keyboard", nullptr, &show_keys);
        ImGui::MenuItem("About picocalc-sim", nullptr, &show_about);
        ImGui::EndMenu();
    }
}

void menu_bar()
{
    if (picocalc_sim_opts.screen_only) {
        menu_height = 0;
        // ImGui sees the mouse over the whole window, the LCD included, though it draws nothing there.
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) && !ImGui::GetIO().WantCaptureMouse)
            ImGui::OpenPopup("##menus");
        if (ImGui::BeginPopup("##menus")) {
            menus();
            ImGui::EndPopup();
        }
        return;
    }
    if (!ImGui::BeginMainMenuBar())
        return;
    menu_height = bar_height = ImGui::GetWindowSize().y;
    menus();
    const char *status = machine_status();
    float w = ImGui::CalcTextSize(status).x + ImGui::GetStyle().ItemSpacing.x;
    if (*status && ImGui::GetContentRegionAvail().x > w) {
        ImGui::SameLine(ImGui::GetWindowWidth() - w);
        ImGui::TextDisabled("%s", status);
    }
    ImGui::EndMainMenuBar();
}

void note(const char *text)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// What each UART's TCP server field holds, and why what was last entered there was refused.
std::string uart_tcp_edit[2], uart_tcp_why[2];

void uart_tcp_field(int u)
{
    char label[32], key[16], status[200];
    snprintf(label, sizeof(label), "UART%d on TCP", u);
    snprintf(key, sizeof(key), "uart%d-tcp", u);
    ImGui::InputTextWithHint(label, "off; a port such as 4000 for a terminal program", &uart_tcp_edit[u]);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        const std::string &spec = uart_tcp_edit[u];
        bool valid = spec.empty() || picocalc_sim_uart_tcp_parse(spec.c_str(), nullptr, nullptr);
        char why[200] = "";
        picocalc_sim_uart_tcp_open(u, spec.c_str(), why, sizeof(why));
        uart_tcp_why[u] = valid ? "" : why;
        if (valid)
            remember(key, spec.empty() ? nullptr : spec.c_str());
    }
    tip("A TCP server for a terminal program, such as PuTTY (Raw) or Tera Term, as the far end of the "
        "UART, as if a USB-serial adapter were on its pins: [ADDR:]PORT, 127.0.0.1 unless ADDR is given, "
        "* for all interfaces. One program at a time can connect, and it stays connected while the "
        "PicoCalc restarts.");
    picocalc_sim_uart_tcp_status(u, status, sizeof(status));
    if (!uart_tcp_why[u].empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.45f, 0.4f, 1));
        ImGui::TextWrapped("%s", uart_tcp_why[u].c_str());
        ImGui::PopStyleColor();
    } else if (*status)
        note(status);
}

std::string gdb_edit, gdb_why;

void gdb_field()
{
    char status[200];
    ImGui::InputTextWithHint("GDB server", "off; a port such as 3333 for GDB", &gdb_edit);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        bool valid = gdb_edit.empty() || picocalc_sim_uart_tcp_parse(gdb_edit.c_str(), nullptr, nullptr);
        char why[200] = "";
        picocalc_sim_gdb_open(gdb_edit.c_str(), why, sizeof(why));
        gdb_why = valid ? "" : why;
        if (valid)
            remember("gdb", gdb_edit.empty() ? nullptr : gdb_edit.c_str());
    }
    tip("A GDB server, as a debug probe on the Pico's SWD pins would give: target remote :PORT in GDB, "
        "or an IDE's debugger, halts both cores to look into them, and can load an ELF file into "
        "flash. [ADDR:]PORT, 127.0.0.1 unless ADDR is given, * for all interfaces. GDB stays "
        "connected while the PicoCalc restarts.");
    picocalc_sim_gdb_status(status, sizeof(status));
    if (!gdb_why.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.45f, 0.4f, 1));
        ImGui::TextWrapped("%s", gdb_why.c_str());
        ImGui::PopStyleColor();
    } else if (*status)
        note(status);
}

bool path_field(const char *label, const char *hint, std::string *path, int kind)
{
    ImGui::PushID(label);
    float button = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(ImGui::CalcItemWidth() - button - ImGui::GetStyle().ItemInnerSpacing.x);
    bool changed = ImGui::InputTextWithHint("##path", hint, path);
    ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
    if (ImGui::Button("Browse..."))
        pick(kind);
    ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::TextUnformatted(label);
    ImGui::PopID();
    return changed;
}

std::string board_label(const picocalc_sim_board_desc_t &d)
{
    char text[128];
    snprintf(text, sizeof(text), "%s (%s, %u MB flash%s%s)", d.name, d.rp2040 ? "RP2040" : "RP2350", d.flash_mb,
             d.psram_mb ? ", PSRAM" : "", d.wifi ? ", WiFi" : "");
    return text;
}

void machine_tab()
{
    ImGui::SeparatorText("At the next restart");
    picocalc_sim_board_desc_t d, chosen = {};
    std::string preview = "(chosen from the UF2)";
    for (int i = 0; picocalc_sim_board_desc(i, &d); i++)
        if (pending.board == d.name) {
            preview = board_label(d);
            chosen = d;
        }
    if (ImGui::BeginCombo("Board", preview.c_str())) {
        for (int i = 0; picocalc_sim_board_desc(i, &d); i++)
            if (ImGui::Selectable(board_label(d).c_str(), pending.board == d.name))
                pending.board = d.name;
        ImGui::EndCombo();
    }
    tip("Each board keeps its own flash, as if the Pico in the PicoCalc were swapped");

    char def[4096];
    picocalc_sim_data_path(def, sizeof(def), "rp2040-rom.elf", false);
    ImGui::BeginDisabled(!chosen.rp2040 && !pending.board.empty());
    path_field("RP2040 ROM", def, &pending.rom, PICK_ROM);
    ImGui::EndDisabled();
    tip("The RP2040's own boot ROM, which picocalc-sim cannot include: b2.elf from "
        "github.com/raspberrypi/pico-bootrom-rp2040/releases");
    ImGui::BeginDisabled(chosen.rp2040);
    // Raspberry Pi's A4 ROM unless another is chosen: A2, picocalc-sim's stand-in, or one from a file,
    // which stays the choice while its path is still empty.
    static bool rom_from_file;
    const std::string &r = pending.rp2350_rom;
    bool a2 = r == "A2" || r == "a2", a4 = r.empty() || r == "A4" || r == "a4", own = r == "stand-in";
    int kind = rom_from_file || !(a2 || a4 || own) ? 3 : a2 ? 1 : own ? 2 : 0;
    static const char *const kinds[] = {"Raspberry Pi's A4, built in", "Raspberry Pi's A2, built in",
                                        "picocalc-sim's stand-in", "Raspberry Pi's, from a file"};
    if (ImGui::Combo("RP2350 ROM", &kind, kinds, 4)) {
        rom_from_file = kind == 3;
        pending.rp2350_rom = kind == 1 ? "A2" : kind == 2 ? "stand-in" : kind == 3 && !a2 && !a4 && !own ? r : "";
    }
    tip("The boot ROM the RP2350 boards run: Raspberry Pi's A4 or A2 release, both built in, "
        "picocalc-sim's own stand-in, which skips the real boot path and has no USB boot, or "
        "another bootrom-combined.bin from github.com/raspberrypi/pico-bootrom-rp2350/releases");
    if (kind == 3)
        path_field("ROM file", "bootrom-combined.bin", &pending.rp2350_rom, PICK_RP2350_ROM);
    ImGui::EndDisabled();

    static const char *const places[] = {"In the data folder", "In memory until picocalc-sim quits", "In a file"};
    ImGui::Combo("Flash", &pending.flash, places, 3);
    if (pending.flash == FLASH_FILE)
        path_field("Flash image", "a file that holds the whole flash", &pending.flash_file, PICK_FLASH);
    else if (pending.flash == FLASH_DEFAULT) {
        char file[64];
        snprintf(file, sizeof(file), "%s.flash", pending.board.empty() ? "BOARD" : pending.board.c_str());
        picocalc_sim_data_path(def, sizeof(def), file, false);
        note(def);
    }
    ImGui::InputTextWithHint("USB/IP", "off; a port such as 3240 to export the USB device on", &pending.usbip);
    tip("A USB/IP server, so another computer or this one can take the board's USB device with "
        "usbip attach -r HOST -b 1-1: [ADDR:]PORT, 127.0.0.1 unless ADDR is given, * for all "
        "interfaces. It plugs the USB cable in.");
    ImGui::Checkbox("Instant SPI, I2C and UART transfers", &pending.fast);
    ImGui::Checkbox("Log faults, unknown ROM calls and bus errors", &pending.trace);

    ImGui::SeparatorText("Now");
    if (ImGui::Checkbox("Run as fast as the host allows", &picocalc_sim_opts.unthrottled))
        remember_on("unthrottled", picocalc_sim_opts.unthrottled);
    if (ImGui::Checkbox("Print what the firmware sends on UART0", &picocalc_sim_opts.console))
        remember_on("console", picocalc_sim_opts.console);
    uart_tcp_field(0);
    uart_tcp_field(1);
    gdb_field();
    if (ImGui::Checkbox("USB cable plugged into emulated host", &picocalc_sim_opts.usb)) {
        picocalc_sim_usb_plug(picocalc_sim_opts.usb);
        remember_on("usb", picocalc_sim_opts.usb);
    }
    tip("picocalc-sim's own USB host resets and enumerates the USB device the firmware presents, and "
        "the Log shows what it found. This computer's USB stack does not see the device; for that, "
        "export it with the USB/IP setting and attach it with usbip attach -r HOST -b 1-1.");
}

void wifi_tab()
{
    ImGui::SeparatorText("At the next restart");
    ImGui::Checkbox("Leave the radio out, as if it never answered", &pending.no_wifi);
    ImGui::BeginDisabled(pending.no_wifi);
    ImGui::TextUnformatted("Access points");
    int remove = -1;
    if (!pending.aps.empty() &&
        ImGui::BeginTable("aps", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("Network name");
        ImGui::TableSetupColumn("Password");
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < pending.aps.size(); i++) {
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##ssid", &pending.aps[i].ssid);
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##password", "none: an open network", &pending.aps[i].password);
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Remove"))
                remove = (int)i;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (remove >= 0)
        pending.aps.erase(pending.aps.begin() + remove);
    if (pending.aps.size() < 16 && ImGui::Button("Add access point"))
        pending.aps.push_back({});
    if (pending.aps.empty())
        note("With none listed, any network name and password the firmware tries will join.");

    ImGui::Spacing();
    ImGui::TextUnformatted("Port forwards");
    remove = -1;
    for (size_t i = 0; i < pending.forwards.size(); i++) {
        ImGui::PushID((int)i + 100);
        float button = ImGui::CalcTextSize("Remove").x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - button - ImGui::GetStyle().ItemSpacing.x);
        ImGui::InputTextWithHint("##forward", "[ADDR:]HOSTPORT:PORT", &pending.forwards[i]);
        ImGui::SameLine();
        if (ImGui::Button("Remove"))
            remove = (int)i;
        ImGui::PopID();
    }
    if (remove >= 0)
        pending.forwards.erase(pending.forwards.begin() + remove);
    if (pending.forwards.size() < 16 && ImGui::Button("Add port forward"))
        pending.forwards.push_back({});
    note("Connections to HOSTPORT on the host (127.0.0.1 unless ADDR is given, * for every interface) reach "
         "the firmware's TCP PORT, as in 2121:21.");
    ImGui::EndDisabled();
}

void devices_tab()
{
    ImGui::SeparatorText("Now");
    bool on = picocalc_sim_machine_running();
    // A draining battery's level moves on its own, and the slider and Charging start from where it is.
    if (on && picocalc_sim_opts.battery_life > 0)
        picocalc_sim_opts.battery = southbridge_battery(picocalc_sim_picocalc.sb);
    if (ImGui::SliderInt("Battery", &picocalc_sim_opts.battery, 0, 100, "%d%%")) {
        set_battery();
        remember_int("battery", picocalc_sim_opts.battery);
    }
    if (ImGui::Checkbox("Charging", &picocalc_sim_opts.charging)) {
        set_battery();
        remember_on("charging", picocalc_sim_opts.charging);
    }
    int life = (int)picocalc_sim_opts.battery_life;
    if (ImGui::InputInt("Battery life", &life, 10, 60)) {
        picocalc_sim_opts.battery_life = life < 0 ? 0 : life;
        if (on)
            southbridge_set_battery_life(picocalc_sim_picocalc.sb, picocalc_sim_opts.battery_life);
        remember_int("battery-life", (int)picocalc_sim_opts.battery_life);
    }
    tip("Emulated minutes a full battery lasts, and an empty one takes to charge; 0 keeps the level "
        "where it is set");
    note(picocalc_sim_opts.battery_life > 0 ? (picocalc_sim_opts.charging ? "Charging over time" : "Running down over time")
                                            : "Stays where it is set");
    if (ImGui::SliderInt("Volume", &picocalc_sim_opts.volume, 0, 100, "%d%%"))
        remember_int("volume", picocalc_sim_opts.volume);
    if (ImGui::Checkbox("Mute", &picocalc_sim_opts.mute))
        remember_on("mute", picocalc_sim_opts.mute);
}

void screenshots_tab()
{
    ImGui::SeparatorText("Now");
    std::string shots = store.shots;
    if (path_field("Screenshots", "folder for F11's screenshots", &shots, PICK_SHOTS))
        choose_shots(shots.c_str());
}

void path_popup();

void settings_contents()
{
    // Fields fill the window up to their labels, the longest of which is this.
    ImGui::PushItemWidth(-(ImGui::CalcTextSize("Screenshots").x + ImGui::GetStyle().ItemInnerSpacing.x));
    if (ImGui::BeginTabBar("tabs")) {
        if (ImGui::BeginTabItem("Machine")) {
            machine_tab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("WiFi")) {
            wifi_tab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Battery and sound")) {
            devices_tab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Screenshots")) {
            screenshots_tab();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::PopItemWidth();
    ImGui::Separator();
    if (pending == applied) {
        ImGui::TextDisabled("No settings are waiting on a restart.");
    } else {
        if (ImGui::Button("Restart now"))
            restart(false);
        ImGui::SameLine();
        if (ImGui::Button("Undo"))
            pending = applied;
        ImGui::SameLine();
        ImGui::TextUnformatted("Some settings are waiting on a restart.");
    }
    if (settings_pick(prompt_kind))
        path_popup();
}

void log_contents()
{
    if (ImGui::Button("Copy")) {
        std::string all;
        for (auto &l : log_lines)
            all += l.second + "\n";
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::BeginChild("lines", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    for (auto &l : log_lines)
        ImGui::TextUnformatted(l.second.c_str());
    if (log_scroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - ImGui::GetTextLineHeight() * 2)
        ImGui::SetScrollHereY(1.0f);
    log_scroll = false;
    ImGui::EndChild();
}

void keys_contents()
{
    static const char *const rows[][2] = {
        {"F1 to F5", "F1 to F5"},
        {"F6 to F10", "Shift+F1 to Shift+F5"},
        {"Page Up, Page Down", "Shift+Up, Shift+Down"},
        {"Home", "Shift+Tab"},
        {"End", "Shift+Del"},
        {"Insert", "Shift+Enter"},
        {"Pause", "Shift+Esc (Brk)"},
        {"F11", "a screenshot, into the screenshot folder"},
        {"F12", "the reset button"},
        {"Shift+F12", "reset into BOOTSEL"},
    };
    note("Keys go to the PicoCalc unless one of picocalc-sim's text fields has them.");
    if (ImGui::BeginTable("keys", 2, ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("Host key");
        ImGui::TableSetupColumn("PicoCalc");
        ImGui::TableHeadersRow();
        for (auto &r : rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", r[0]);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", r[1]);
        }
        ImGui::EndTable();
    }
    note("Dropping a .uf2 or .elf file on the window flashes it; dropping a .img file inserts it as the SD card.");
}

void about_contents()
{
    int v = SDL_GetVersion();
    ImGui::Text("picocalc-sim - %s", picocalc_sim_version);
    ImGui::TextWrapped("A PicoCalc simulator/emulator (RP2350 or RP2040)");
    ImGui::TextWrapped("Copyright 2026, Steve Gibson <steve@stevegibson.com>");
    ImGui::TextUnformatted("(MIT license)");
    ImGui::Spacing();
    ImGui::Text("SDL %d.%d.%d (zlib license)", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v),
                SDL_VERSIONNUM_MICRO(v));
    ImGui::Text("Dear ImGui %s (MIT license)", IMGUI_VERSION);
    ImGui::TextUnformatted("lwIP (BSD license)");
    ImGui::TextUnformatted("FatFs R0.15 in picocalc-sim-mkcard (BSD-style license)");
    ImGui::TextUnformatted("Raspberry Pi's RP2350 boot ROMs A2 and A4 (BSD license)");
}

void erase_popup()
{
    if (ask_erase) {
        ImGui::OpenPopup("Erase flash?");
        ask_erase = false;
    }
    if (!ImGui::BeginPopupModal("Erase flash?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    const char *board = !pending.board.empty() ? pending.board.c_str() : "the board's";
    ImGui::Text("Everything in %s flash is lost,\nand the machine restarts with it erased.", board);
    if (ImGui::Button("Erase and restart")) {
        restart(true);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Where the desktop has no file dialog to offer, the path is typed instead.
void path_popup()
{
    if (ask_path) {
        ImGui::OpenPopup("Choose a file");
        ask_path = false;
    }
    if (!ImGui::BeginPopupModal("Choose a file", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::TextUnformatted(pick_title(prompt_kind));
    ImGui::TextDisabled("No file dialog could be opened, so type the path.");
    ImGui::SetNextItemWidth(420 * content_scale);
    if (ImGui::IsWindowAppearing())
        ImGui::SetKeyboardFocusHere();
    bool enter = ImGui::InputText("##path", &prompt_path, ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::Button("OK") || enter) {
        if (!prompt_path.empty())
            chose(prompt_kind, prompt_path.c_str());
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void screenshot_note()
{
    Uint64 now = SDL_GetTicks();
    if (now >= shot_note.until)
        return;
    const std::string &title = shot_note.title;
    const char *name = base_name(shot_note.path.c_str());
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGuiStyle &style = ImGui::GetStyle();
    float margin = 8 * content_scale, lcd_width = vp->Size.x - terminal_width();
    float text = std::max({ImGui::CalcTextSize(title.c_str()).x, ImGui::CalcTextSize(name).x,
                           ImGui::CalcTextSize(shot_note.path.c_str()).x});
    float width = std::min(text + 2 * style.WindowPadding.x + 1, lcd_width - 2 * margin);
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + lcd_width - margin, vp->Pos.y + menu_height + margin),
                            ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, vp->Size.y - menu_height - 2 * margin));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::min(1.0f, (shot_note.until - now) / 500.0f));
    // Never takes a click or the keyboard, so that the PicoCalc keeps both while it shows.
    ImGui::Begin("##screenshot", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoSavedSettings);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::PushStyleColor(ImGuiCol_Text, shot_note.ok ? ImVec4(0.45f, 0.85f, 0.45f, 1) : ImVec4(1, 0.45f, 0.4f, 1));
    ImGui::TextWrapped("%s", title.c_str());
    ImGui::PopStyleColor();
    if (*name) {
        ImGui::TextWrapped("%s", name);
        note(shot_note.path.c_str());
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void stopped_panel()
{
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + menu_height));
    ImGui::SetNextWindowSize(ImVec2(vp->Size.x, vp->Size.y - menu_height));
    ImGui::Begin("##stopped", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::TextUnformatted("The machine could not start:");
    ImGui::Spacing();
    for (auto &l : log_lines)
        if (l.first >= start_mark)
            ImGui::TextWrapped("%s", l.second.c_str());
    ImGui::Spacing();
    note("Change what it needs in the settings, then try again.");
    if (ImGui::Button("Settings..."))
        show_settings = true;
    ImGui::SameLine();
    if (ImGui::Button("Try again"))
        restart(false);
    ImGui::End();
}


// The windows of picocalc-sim's own beside the PicoCalc's: OS windows, each with a Dear ImGui context
// of its own, so that each is as big as it needs to be whatever the LCD's scale, and their tooltips
// are not cut off at the edge of the PicoCalc's window.
struct tool_window {
    const char *title;
    bool *shown;
    void (*contents)();
    // Points wide, and whether the window fits its contents each frame rather than taking the
    // size it is given.
    float width;
    bool fits;
    SDL_Window *win;
    SDL_Renderer *ren;
    ImGuiContext *ctx;
    // Frames laid out while hidden, so that it is first shown at the size its contents need.
    int frames;
};

tool_window tools[] = {
    {"Settings", &show_settings, settings_contents, 520, true, nullptr, nullptr, nullptr, 0},
    {"Log", &show_log, log_contents, 560, false, nullptr, nullptr, nullptr, 0},
    {"Keyboard", &show_keys, keys_contents, 480, true, nullptr, nullptr, nullptr, 0},
    {"About picocalc-sim", &show_about, about_contents, 420, true, nullptr, nullptr, nullptr, 0},
};

ImGuiContext *main_ctx;

// Each context looks the same, and its backends drive the one window it draws in.
void setup_context(SDL_Window *w, SDL_Renderer *r)
{
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    // The LCD's text showing through would make the windows hard to read.
    style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    style.Colors[ImGuiCol_PopupBg].w = 1.0f;
    style.ScaleAllSizes(content_scale);
    style.FontScaleDpi = content_scale;
    io.Fonts->AddFontDefault();
    ImGui_ImplSDL3_InitForSDLRenderer(w, r);
    ImGui_ImplSDLRenderer3_Init(r);
}

void open_tool(tool_window &t)
{
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, t.title);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, (Sint64)(t.width * content_scale));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, (Sint64)(240 * content_scale));
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, !t.fits);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
    t.win = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    if (t.win)
        t.ren = SDL_CreateRenderer(t.win, nullptr);
    if (t.win && !t.ren)
        t.ren = SDL_CreateRenderer(t.win, SDL_SOFTWARE_RENDERER);
    if (!t.ren) {
        picocalc_sim_log("cannot open the %s window: %s", t.title, SDL_GetError());
        if (t.win)
            SDL_DestroyWindow(t.win);
        t.win = nullptr;
        *t.shown = false;
        return;
    }
    // A child of the PicoCalc's window stays above it, and goes with it when that is minimised.
    SDL_SetWindowParent(t.win, window);
    t.ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(t.ctx);
    setup_context(t.win, t.ren);
    ImGui::SetCurrentContext(main_ctx);
    t.frames = 0;
}

void close_tool(tool_window &t)
{
    ImGui::SetCurrentContext(t.ctx);
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(t.ctx);
    ImGui::SetCurrentContext(main_ctx);
    SDL_DestroyRenderer(t.ren);
    SDL_DestroyWindow(t.win);
    t.win = nullptr;
    t.ren = nullptr;
    t.ctx = nullptr;
}

// Beside the PicoCalc's window, or beside another of these windows: of the places next to them that
// are on the screen, the one that covers least of the PicoCalc's window and of the others open, and
// among those the first of to the right of the PicoCalc's window, then to its left, highest first.
void place_tool(tool_window &t)
{
    std::vector<SDL_Rect> taken;
    SDL_Rect main;
    SDL_GetWindowPosition(window, &main.x, &main.y);
    SDL_GetWindowSize(window, &main.w, &main.h);
    for (auto &o : tools) {
        SDL_Rect r;
        if (&o == &t || !o.win || o.frames < 3)
            continue;
        SDL_GetWindowPosition(o.win, &r.x, &r.y);
        SDL_GetWindowSize(o.win, &r.w, &r.h);
        taken.push_back(r);
    }
    int tw, th, gap = (int)(8 * content_scale);
    SDL_GetWindowSize(t.win, &tw, &th);
    SDL_Rect screen = main;
    if (!SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &screen))
        screen = {main.x - tw - gap, main.y, main.w + 2 * (tw + gap), std::max(main.h, th)};
    std::vector<int> xs = {main.x + main.w + gap, main.x - gap - tw}, ys = {main.y};
    for (auto &r : taken) {
        xs.push_back(r.x + r.w + gap);
        xs.push_back(r.x - gap - tw);
        ys.push_back(r.y);
        ys.push_back(r.y + r.h + gap);
    }
    std::sort(ys.begin(), ys.end());
    auto overlap = [](const SDL_Rect &a, const SDL_Rect &b) {
        SDL_Rect r;
        return SDL_GetRectIntersection(&a, &b, &r) ? (long)r.w * r.h : 0L;
    };
    long best = -1;
    SDL_Point at = {main.x + gap, main.y + gap};
    for (int x : xs) {
        for (int y : ys) {
            SDL_Rect r = {std::clamp(x, screen.x, std::max(screen.x, screen.x + screen.w - tw)),
                          std::clamp(y, screen.y, std::max(screen.y, screen.y + screen.h - th)), tw, th};
            long cost = 2 * overlap(r, main);
            for (auto &o : taken)
                cost += overlap(r, o);
            if (best < 0 || cost < best) {
                best = cost;
                at = {r.x, r.y};
            }
        }
    }
    SDL_SetWindowPosition(t.win, at.x, at.y);
}

void tool_frame(tool_window &t)
{
    ImGui::SetCurrentContext(t.ctx);
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);
    ImGui::Begin(t.title, nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    t.contents();
    // What the contents took last frame, whatever the window's size: ImGui's own fitting of a window
    // stops at the edge of the OS window, which here is the very thing being fitted.
    ImGuiWindow *iw = ImGui::GetCurrentWindow();
    ImVec2 size(t.width * content_scale, iw->ContentSizeIdeal.y + 2 * iw->WindowPadding.y);
    ImGui::End();
    ImGui::Render();
    const ImVec4 &bg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    SDL_SetRenderDrawColorFloat(t.ren, bg.x, bg.y, bg.z, 1.0f);
    SDL_RenderClear(t.ren);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), t.ren);
    SDL_RenderPresent(t.ren);
    ImGui::SetCurrentContext(main_ctx);
    if (t.fits) {
        int w, h, nw = (int)std::ceil(size.x), nh = (int)std::ceil(size.y);
        SDL_GetWindowSize(t.win, &w, &h);
        if (nw != w || nh != h)
            SDL_SetWindowSize(t.win, nw, nh);
    }
    // The contents are measured a frame after they are laid out, and the size set from that takes
    // another to arrive.
    if (++t.frames == 3) {
        place_tool(t);
        SDL_ShowWindow(t.win);
    }
}

void tool_frames()
{
    for (auto &t : tools) {
        if (*t.shown && !t.win)
            open_tool(t);
        else if (!*t.shown && t.win)
            close_tool(t);
        if (t.win)
            tool_frame(t);
    }
}

tool_window *tool_for(SDL_Window *w)
{
    for (auto &t : tools)
        if (w && t.win == w)
            return &t;
    return nullptr;
}

SDL_Window *dialog_parent(int kind)
{
    if (settings_pick(kind) && tools[0].win)
        return tools[0].win;
    return window;
}

} // namespace

void ui_init(SDL_Window *w, SDL_Renderer *r)
{
    window = w;
    renderer = r;
    content_scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (content_scale < 1.0f)
        content_scale = 1.0f;
    dialog_event = SDL_RegisterEvents(1);

    IMGUI_CHECKVERSION();
    main_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(main_ctx);
    setup_context(w, r);

    pending = applied = from_opts();
    to_opts(applied);
    set_shots(picocalc_sim_opts.screenshot_dir);
    if (picocalc_sim_opts.card_path) {
        store.card = picocalc_sim_opts.card_path;
        picocalc_sim_opts.card_path = store.card.c_str();
    }
    if (picocalc_sim_opts.wav_path)
        store.wav = picocalc_sim_opts.wav_path;
    if (picocalc_sim_opts.gif_path)
        gif_path = picocalc_sim_opts.gif_path;
    for (int u = 0; u < 2; u++)
        if (picocalc_sim_opts.uart_tcp[u])
            uart_tcp_edit[u] = picocalc_sim_opts.uart_tcp[u];
    if (picocalc_sim_opts.gdb)
        gdb_edit = picocalc_sim_opts.gdb;
    if (picocalc_sim_opts.uf2_path)
        remember_uf2(picocalc_sim_opts.uf2_path);

    // The menu bar's height is only known from a frame laid out with the fonts.
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    menu_height = bar_height = ImGui::GetFrameHeight();
    if (picocalc_sim_opts.screen_only)
        menu_height = 0;
    if (picocalc_sim_opts.always_on_top)
        SDL_SetWindowAlwaysOnTop(window, true);
    term_char_w = ImGui::CalcTextSize("M").x;
    term_line_h = ImGui::GetTextLineHeight();
    ImGui::EndFrame();
    if (picocalc_sim_opts.terminal != PICOCALC_SIM_PORT_NONE) {
        show_terminal = true;
        term_shown = picocalc_sim_opts.terminal;
        term_select_tab = true;
        picocalc_sim_usb_serial_attach(PICOCALC_SIM_TERMINAL_WINDOW, true);
    }
}

void ui_shutdown(void)
{
    if (save_at)
        picocalc_sim_settings_save();
    for (auto &t : tools)
        if (t.win)
            close_tool(t);
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
}

void ui_fit_window(float scale)
{
    float side = PICOCALC_SIM_LCD_WIDTH * scale * content_scale;
    float top = picocalc_sim_opts.screen_only ? 0 : bar_height;
    SDL_SetWindowSize(window, (int)std::lround(side + terminal_width()), (int)std::lround(side + top));
}

float ui_side_width(void)
{
    return terminal_width() * SDL_GetWindowPixelDensity(window);
}

bool ui_event(const SDL_Event *e)
{
    if (e->type == dialog_event) {
        char *path = (char *)e->user.data1;
        if (path) {
            chose(e->user.code, path);
            SDL_free(path);
        } else if (e->user.data2) {
            prompt_kind = e->user.code;
            prompt_path.clear();
            ask_path = true;
        }
        return true;
    }
    // Nothing done in one of picocalc-sim's own windows is the PicoCalc's.
    if (tool_window *t = tool_for(SDL_GetWindowFromEvent(e))) {
        if (e->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
            *t->shown = false;
        ImGui::SetCurrentContext(t->ctx);
        ImGui_ImplSDL3_ProcessEvent(e);
        ImGui::SetCurrentContext(main_ctx);
        return true;
    }
    bool wanted = ImGui::GetIO().WantCaptureKeyboard;
    // ImGui takes in one key change a frame, so keys typed at the PicoCalc would queue up ahead of
    // the next click on a menu; letting every key-up through clears any key it saw go down.
    if (e->type == SDL_EVENT_KEY_DOWN && !wanted)
        return false;
    ImGui_ImplSDL3_ProcessEvent(e);
    bool key = e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP || e->type == SDL_EVENT_TEXT_INPUT;
    return key && wanted;
}

bool ui_wants_keyboard(void)
{
    SDL_Window *focus = SDL_GetKeyboardFocus();
    return (focus && focus != window) || main_ctx->IO.WantCaptureKeyboard;
}

void ui_drop_file(const char *path)
{
    size_t n = strlen(path);
    if (n > 4 && SDL_strcasecmp(path + n - 4, ".img") == 0)
        insert_card(path);
    else
        flash_uf2(path);
}

void ui_screenshot(void)
{
    char path[1100], why[256];
    shot_note.ok = picocalc_sim_screenshot_auto(path, sizeof(path), why, sizeof(why));
    shot_note.path = path;
    shot_note.title = shot_note.ok ? "Screenshot saved" : std::string("Screenshot failed: ") + why;
    shot_note.until = SDL_GetTicks() + (shot_note.ok ? 4000 : 8000);
}

void reflash(const char *done)
{
    char why[256] = "";
    std::string path = reload.path;
    if (path.empty())
        snprintf(why, sizeof(why), "no UF2 has been flashed yet");
    shot_note.ok = !path.empty() && flash_uf2(path.c_str(), why, sizeof(why));
    shot_note.path = path;
    shot_note.title = shot_note.ok ? done : std::string("Could not flash it again: ") + why;
    shot_note.until = SDL_GetTicks() + (shot_note.ok ? 3000 : 8000);
}

void ui_reflash(void)
{
    reflash("Flashed again");
}

void ui_record_gif(void)
{
    if (picocalc_gif_recording()) {
        picocalc_gif_close();
        shot_note.ok = true;
        shot_note.title = "GIF saved";
        shot_note.path = gif_path;
        shot_note.until = SDL_GetTicks() + 4000;
        return;
    }
    char path[1100], why[256] = "";
    picocalc_sim_shot_path(path, sizeof(path), "gif");
    shot_note.ok = picocalc_sim_machine_running() && picocalc_gif_record(path, why, sizeof(why));
    if (!picocalc_sim_machine_running())
        snprintf(why, sizeof(why), "the machine is stopped");
    gif_path = path;
    shot_note.path = shot_note.ok ? "" : path;
    shot_note.title = shot_note.ok ? "Recording a GIF" : std::string("GIF failed: ") + why;
    shot_note.until = SDL_GetTicks() + (shot_note.ok ? 2000 : 8000);
}

void ui_toggle_screen_only(void)
{
    set_screen_only(!picocalc_sim_opts.screen_only);
}

// Twice a second, while watching is on; a file being rewritten is left until a check finds its size
// and time unchanged, and one that is missing, as while a build replaces it, is checked again later.
void watch_uf2()
{
    if (!picocalc_sim_opts.watch || reload.path.empty() || SDL_GetTicks() < reload.next_check)
        return;
    reload.next_check = SDL_GetTicks() + 500;
    Sint64 size;
    SDL_Time mtime;
    if (!file_stamp(reload.path.c_str(), &size, &mtime))
        return;
    if (size != reload.size || mtime != reload.mtime) {
        reload.size = size;
        reload.mtime = mtime;
        reload.changing = true;
    } else if (reload.changing) {
        reload.changing = false;
        reflash("Changed, so flashed again");
    }
}

// Programs that paste an image take PNG or BMP. SDL puts only the first image format offered on the
// Windows clipboard, and nearly every Windows program pastes BMP.
void ui_copy_screen(void)
{
    static uint32_t pixels[PICOCALC_SIM_LCD_WIDTH * PICOCALC_SIM_LCD_HEIGHT];
#ifdef _WIN32
    static const char *mime_types[] = {"image/bmp", "image/png"};
#else
    static const char *mime_types[] = {"image/png", "image/bmp"};
#endif
    const char *why = nullptr;
    clip_image *c = nullptr;
    if (!picocalc_sim_lcd_grab(pixels)) {
        why = "the machine is stopped";
    } else {
        c = new clip_image{};
        c->png = picocalc_sim_png_encode(pixels, PICOCALC_SIM_LCD_WIDTH, PICOCALC_SIM_LCD_HEIGHT, &c->png_len);
        c->bmp = picocalc_sim_bmp_encode(pixels, PICOCALC_SIM_LCD_WIDTH, PICOCALC_SIM_LCD_HEIGHT, &c->bmp_len);
        if (!c->png || !c->bmp) {
            why = "out of memory";
            clip_free(c);
        } else if (!SDL_SetClipboardData(clip_data, clip_free, c, mime_types, 2)) {
            // SDL keeps the data even then, and frees it with clip_free when the clipboard next changes.
            why = SDL_GetError();
        }
    }
    shot_note.ok = why == nullptr;
    shot_note.path.clear();
    shot_note.title = why ? std::string("Copy failed: ") + why : "Screen copied to the clipboard";
    shot_note.until = SDL_GetTicks() + (why ? 8000 : 3000);
    if (why)
        picocalc_sim_log("cannot copy the screen: %s", why);
}

void ui_restarting(void)
{
    start_mark = picocalc_sim_log_count();
}

bool ui_take_boot_key(void)
{
    bool take = boot_key;
    boot_key = false;
    return take;
}

float ui_frame(void)
{
    tool_frames();
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    poll_log();
    if (picocalc_sim_machine_running() && applied.board.empty()) {
        // Pinned, so that a restart without the UF2 that chose the board stays on it.
        applied.board = pending.board = picocalc_sim_board_name();
    }
    static unsigned seen_starts;
    if (picocalc_sim_machine_running() && picocalc_sim_machine_starts() != seen_starts) {
        // The next launch comes back to it, as the PicoCalc keeps the Pico it was last given.
        seen_starts = picocalc_sim_machine_starts();
        remember("board", picocalc_sim_board_name());
    }
    if (save_at && SDL_GetTicks() >= save_at) {
        save_at = 0;
        picocalc_sim_settings_save();
    }
    watch_uf2();
    menu_bar();
    if (show_terminal && !picocalc_sim_opts.screen_only)
        terminal_panel();
    if (!picocalc_sim_machine_running())
        stopped_panel();
    screenshot_note();
    erase_popup();
    if (!(settings_pick(prompt_kind) && tools[0].win))
        path_popup();
    ImGui::Render();
    return menu_height * SDL_GetWindowPixelDensity(window);
}

void ui_render(void)
{
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
}
