#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
// Only to ask the SDL backend for text input while the terminal has the keyboard.
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "misc/cpp/imgui_stdlib.h"

#include "cardimg.h"
#include "picocalc-sim/debugger.h"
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

bool show_settings, show_log, show_keys, show_about, show_terminal, show_files, show_debugger;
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
    std::string board, rom, rp2350_rom, flash_file, usbip, kbd_firmware;
    int flash = FLASH_DEFAULT;
    bool fast = false, protection = false, trace = false, no_wifi = false;
    std::vector<access_point> aps;
    std::vector<std::string> forwards;

    // Rows left empty are not passed on, so they change nothing.
    bool operator==(const start_options &o) const
    {
        return board == o.board && rom == o.rom && rp2350_rom == o.rp2350_rom && kbd_firmware == o.kbd_firmware &&
               flash == o.flash &&
               flash_file == o.flash_file && usbip == o.usbip && fast == o.fast &&
               protection == o.protection && trace == o.trace && no_wifi == o.no_wifi && named(aps) == named(o.aps) &&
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
    std::string board, rom, rp2350_rom, flash, card, shots, wav, usbip, kbd_firmware;
    std::string aps[16], forwards[16];
} store;

std::deque<std::pair<unsigned, std::string>> log_lines;
unsigned log_seen, start_mark;
bool log_scroll;

// When changed settings are next written to the settings file, or 0.
Uint64 save_at;

enum pick_kind {
    PICK_UF2,
    PICK_CARD,
    PICK_WAV,
    PICK_ROM,
    PICK_RP2350_ROM,
    PICK_FLASH,
    PICK_SHOTS,
    PICK_FILES_IMAGE,
    PICK_FILES_ADD,
    PICK_FILES_ADD_DIR,
    PICK_FILES_EXTRACT,
    PICK_FILES_NEW,
    PICK_FILES_FILL,
    PICK_SYMBOLS,
    PICK_PROFILE,
    PICK_PROFILE_FOLDED,
    PICK_HISTORY,
    PICK_HISTORY_FULL,
};
void debugger_load_symbols(const char *path);
void debugger_save_profile(const char *path, bool folded);
void debugger_save_history(const char *path, bool full);
void files_open(const char *path);
void files_add(std::vector<std::string> paths);
void files_extract_to(const char *host_dir);
void files_create(const char *path);
void files_fill(const char *host_dir);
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
    if (o.kbd_firmware)
        s.kbd_firmware = o.kbd_firmware;
    if (o.flash_path && !strcmp(o.flash_path, "none"))
        s.flash = FLASH_MEMORY;
    else if (o.flash_path) {
        s.flash = FLASH_FILE;
        s.flash_file = o.flash_path;
    }
    if (o.usbip)
        s.usbip = o.usbip;
    s.fast = o.fast;
    s.protection = o.protection;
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
    if (now.kbd_firmware != was.kbd_firmware)
        remember("kbd-firmware", now.kbd_firmware.empty() ? nullptr : now.kbd_firmware.c_str());
    if (now.flash != was.flash || now.flash_file != was.flash_file)
        remember("flash", now.flash == FLASH_MEMORY                          ? "none"
                          : now.flash == FLASH_FILE && !now.flash_file.empty() ? now.flash_file.c_str()
                                                                               : nullptr);
    if (now.usbip != was.usbip)
        remember("usbip", now.usbip.empty() ? nullptr : now.usbip.c_str());
    if (now.fast != was.fast)
        remember_on("fast", now.fast);
    if (now.protection != was.protection)
        remember_on("protection", now.protection);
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
    store.kbd_firmware = s.kbd_firmware;
    o.kbd_firmware = store.kbd_firmware.empty() ? nullptr : store.kbd_firmware.c_str();
    store.flash = s.flash == FLASH_MEMORY ? "none" : s.flash_file;
    o.flash_path = s.flash == FLASH_DEFAULT || store.flash.empty() ? nullptr : store.flash.c_str();
    store.usbip = s.usbip;
    o.usbip = store.usbip.empty() ? nullptr : store.usbip.c_str();
    // The server is on the far end of the cable, so it needs the cable in.
    if (o.usbip)
        o.usb = true;
    o.fast = s.fast;
    o.protection = s.protection;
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
    case PICK_FILES_IMAGE: files_open(path); break;
    case PICK_FILES_ADD:
    case PICK_FILES_ADD_DIR: files_add({path}); break;
    case PICK_FILES_EXTRACT: files_extract_to(path); break;
    case PICK_FILES_NEW: files_create(path); break;
    case PICK_FILES_FILL: files_fill(path); break;
    case PICK_SYMBOLS: debugger_load_symbols(path); break;
    case PICK_PROFILE: debugger_save_profile(path, false); break;
    case PICK_PROFILE_FOLDED: debugger_save_profile(path, true); break;
    case PICK_HISTORY: debugger_save_history(path, false); break;
    case PICK_HISTORY_FULL: debugger_save_history(path, true); break;
    }
}

// SDL may call this on another thread, so the answer goes back through the event queue.
void SDLCALL dialog_done(void *kind, const char *const *files, int filter)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = dialog_event;
    e.user.code = (Sint32)(intptr_t)kind;
    if (!files) {
        e.user.data2 = (void *)1;
    } else if (files[0]) {
        // Every file chosen, each followed by a NUL, with another NUL after the last.
        size_t len = 1;
        for (int i = 0; files[i]; i++)
            len += strlen(files[i]) + 1;
        char *all = (char *)SDL_malloc(len), *p = all;
        for (int i = 0; files[i]; i++) {
            size_t n = strlen(files[i]) + 1;
            memcpy(p, files[i], n);
            p += n;
        }
        *p = 0;
        e.user.data1 = all;
    }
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
    case PICK_FILES_IMAGE: return "SD card image to browse";
    case PICK_FILES_ADD: return "Files to put on the card";
    case PICK_FILES_ADD_DIR: return "Folder to put on the card";
    case PICK_FILES_EXTRACT: return "Folder to copy them to";
    case PICK_FILES_NEW: return "New SD card image";
    case PICK_FILES_FILL: return "Folder whose contents go on the new card";
    case PICK_SYMBOLS: return "The firmware's ELF file, for its names";
    case PICK_PROFILE: return "Text file to save the profile to";
    case PICK_PROFILE_FOLDED: return "Text file to save the samples and their callers to";
    case PICK_HISTORY: return "Text file to save the history to";
    case PICK_HISTORY_FULL: return "Text file to save every instruction of the history to";
    }
    return "";
}

// The file choices made in Settings, whose dialogs and prompts belong to its window.
bool settings_pick(int kind)
{
    return kind == PICK_ROM || kind == PICK_RP2350_ROM || kind == PICK_FLASH || kind == PICK_SHOTS;
}

// Those made in the SD card files window, likewise.
bool files_pick(int kind)
{
    return kind >= PICK_FILES_IMAGE && kind <= PICK_FILES_FILL;
}

SDL_Window *dialog_parent(int kind);

// The file choices made in the Debugger window, whose dialogs and prompts belong to its window.
bool debugger_pick(int kind)
{
    return kind == PICK_SYMBOLS || kind == PICK_PROFILE || kind == PICK_PROFILE_FOLDED || kind == PICK_HISTORY ||
           kind == PICK_HISTORY_FULL;
}

void pick(int kind)
{
    static const SDL_DialogFileFilter uf2[] = {{"UF2 or ELF firmware", "uf2;elf"}, {"All files", "*"}};
    static const SDL_DialogFileFilter card[] = {{"SD card images", "img;bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter wav[] = {{"WAV audio", "wav"}};
    static const SDL_DialogFileFilter rom[] = {{"RP2040 boot ROM", "elf;bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter rom2350[] = {{"RP2350 boot ROM", "bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter flash[] = {{"Flash images", "flash;bin"}, {"All files", "*"}};
    static const SDL_DialogFileFilter elf[] = {{"ELF files", "elf"}, {"All files", "*"}};
    static const SDL_DialogFileFilter text[] = {{"Text files", "txt"}, {"All files", "*"}};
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
    case PICK_FILES_IMAGE: SDL_ShowOpenFileDialog(dialog_done, ud, parent, card, 2, nullptr, false); break;
    case PICK_FILES_ADD: SDL_ShowOpenFileDialog(dialog_done, ud, parent, nullptr, 0, nullptr, true); break;
    case PICK_FILES_NEW: SDL_ShowSaveFileDialog(dialog_done, ud, parent, card, 2, nullptr); break;
    case PICK_FILES_ADD_DIR:
    case PICK_FILES_EXTRACT:
    case PICK_FILES_FILL: SDL_ShowOpenFolderDialog(dialog_done, ud, parent, nullptr, false); break;
    case PICK_SYMBOLS: SDL_ShowOpenFileDialog(dialog_done, ud, parent, elf, 2, nullptr, false); break;
    case PICK_PROFILE:
    case PICK_PROFILE_FOLDED:
    case PICK_HISTORY:
    case PICK_HISTORY_FULL: SDL_ShowSaveFileDialog(dialog_done, ud, parent, text, 2, nullptr); break;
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
        return picocalc_sim_debugger_gdb_only() ? "halted by GDB" : "halted by the debugger";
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
        ImGui::Separator();
        ImGui::MenuItem("Files...", nullptr, &show_files);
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
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Debug")) {
        ImGui::MenuItem("Debugger", nullptr, &show_debugger);
        tip("Registers, code, memory and the peripherals, with halting, stepping and breakpoints");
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

    // 1.7 answers as 1.6 does, so it is not offered apart
    static const char *const firmware_names[] = {"1.6", "1.4", "1.2", "jcs"};
    static const char *const firmware_labels[] = {"clockworkpi's 1.6 or 1.7", "clockworkpi's 1.4", "clockworkpi's 1.2",
                                                  "jcs's rewrite"};
    int firmware = 0;
    for (int i = 1; i < 4; i++)
        if (pending.kbd_firmware == firmware_names[i])
            firmware = i;
    if (ImGui::Combo("Keyboard firmware", &firmware, firmware_labels, 4))
        pending.kbd_firmware = firmware ? firmware_names[firmware] : "";
    tip("The keyboard controller's firmware. Only 1.6 and later give their version, and 1.2 has no "
        "power-off; 1.6 rounds the backlights to steps; jcs's rewrite takes backlight steps 0 to 9 and "
        "power-off and reset with a mode in bits 7-6. Every one sends a held key again from about 300 ms.");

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
    ImGui::Checkbox("Enforce stack limits, privilege and the MPU", &pending.protection);
    tip("As the RP2350 does. Firmware that uses them runs slower, nearly twice for some; without this "
        "they are kept as set but not enforced.");
    ImGui::Checkbox("Log faults, unknown ROM calls and bus errors", &pending.trace);

    ImGui::SeparatorText("Now");
    if (ImGui::Checkbox("Run as fast as the host allows", &picocalc_sim_opts.unthrottled))
        remember_on("unthrottled", picocalc_sim_opts.unthrottled);
    if (ImGui::Checkbox("Print what the firmware sends on UART0", &picocalc_sim_opts.console))
        remember_on("console", picocalc_sim_opts.console);
    if (ImGui::Checkbox("Keep LCD transfers after too short a chip select gap", &picocalc_sim_opts.lcd_warn_only))
        remember_on("lcd-warn-only", picocalc_sim_opts.lcd_warn_only);
    tip("The panel loses a transfer that starts under 40 ns after chip select went high; with this, "
        "it is drawn and the gap is only logged.");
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


// The SD card files window: the FAT volume in a card image, read and changed through FatFs while
// the firmware is not using the image.
struct {
    std::string image, dir = "/";
    // Whether an image has been chosen since the window opened, which then starts on the card in
    // the PicoCalc, or failing that the last one inserted.
    bool chosen;
    bool mounted, writable, in_use;
    cardimg_info_t info;
    std::vector<cardimg_entry_t> entries;
    std::set<std::string> selected;
    // The entry a shift-click selects from.
    std::string anchor;
    // What was last done, or the problem that stopped it.
    std::string message;
    bool message_bad;
    int warnings;
    std::string confirm_text, confirm_button;
    std::function<void()> confirm_do;
    bool ask_confirm;
    // The entry being renamed, or empty for a new folder.
    std::string rename_from, name_edit;
    bool ask_name;
    int new_mb = 512;
    char new_label[12] = "PICOCALC";
    std::string new_fill;
    bool ask_new;
    std::vector<std::string> dropped;
} files;

// The firmware keeps parts of the card's FAT in its own memory, so a change made under it would be
// undone or corrupted by its next write.
bool files_in_use()
{
    return picocalc_sim_machine_running() && sdcard_present(picocalc_sim_picocalc.sd) &&
           picocalc_sim_opts.card_path && files.image == picocalc_sim_opts.card_path;
}

void files_say(bool bad, const std::string &text)
{
    files.message = text;
    files.message_bad = bad;
}

void files_warn(const char *msg)
{
    picocalc_sim_log("SD card files: %s", msg);
    files.warnings++;
}

std::string files_path(const std::string &name)
{
    return files.dir == "/" ? "/" + name : files.dir + "/" + name;
}

// Opened again each time, as what is on the image may have changed since, by the firmware or
// another program.
void files_reload()
{
    files.entries.clear();
    files.mounted = false;
    files.in_use = files_in_use();
    if (files.image.empty()) {
        cardimg_close(nullptr, 0);
        return;
    }
    char err[1024] = "";
    files.writable = !files.in_use;
    if (!cardimg_open(files.image.c_str(), files.writable, err, sizeof(err)) && files.writable) {
        // An image file the host will not let us write can still be read.
        err[0] = 0;
        files.writable = false;
        cardimg_open(files.image.c_str(), false, err, sizeof(err));
    }
    if (!cardimg_is_open()) {
        files_say(true, err);
        return;
    }
    cardimg_info(&files.info);
    cardimg_entry_t *list;
    int n = cardimg_list(files.dir.c_str(), &list, err, sizeof(err));
    if (n < 0 && files.dir != "/") {
        // The folder is gone, perhaps deleted by the firmware.
        files.dir = "/";
        err[0] = 0;
        n = cardimg_list("/", &list, err, sizeof(err));
    }
    if (n < 0) {
        files_say(true, err);
        return;
    }
    files.entries.assign(list, list + n);
    free(list);
    files.mounted = true;
    std::set<std::string> still;
    for (auto &e : files.entries)
        if (files.selected.count(e.name))
            still.insert(e.name);
    files.selected.swap(still);
}

void files_open(const char *path)
{
    files.image = path;
    files.chosen = true;
    files.dir = "/";
    files.selected.clear();
    files.message.clear();
    files_reload();
}

void files_enter(const std::string &name)
{
    files.dir = files_path(name);
    files.selected.clear();
    files_reload();
}

void files_up()
{
    if (files.dir == "/")
        return;
    size_t slash = files.dir.rfind('/');
    std::string left = files.dir.substr(slash + 1);
    files.dir = slash ? files.dir.substr(0, slash) : "/";
    files.selected = {left};
    files.anchor = left;
    files_reload();
}

bool files_can_write()
{
    if (files_in_use() != files.in_use)
        files_reload();
    if (files.mounted && files.writable)
        return true;
    files_say(true, files.in_use ? "Eject the card from the PicoCalc to change it." : "The image can only be read.");
    return false;
}

void files_confirm(const std::string &text, const char *button, std::function<void()> fn)
{
    files.confirm_text = text;
    files.confirm_button = button;
    files.confirm_do = std::move(fn);
    files.ask_confirm = true;
}

std::string files_count(int n, const char *one, const char *many)
{
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

// The outcome of copying files to or from the card, which goes on past a file it cannot copy.
void files_done(bool ok, const char *err, const char *done, int nfiles, int ndirs, const std::string &where = "")
{
    std::string text = done + files_count(nfiles, "file", "files");
    if (ndirs)
        text += " and " + files_count(ndirs, "folder", "folders");
    text += where + ".";
    if (!ok) {
        text = std::string(err) + ". " + text;
        if (files.warnings > 1)
            text += " The log lists all " + std::to_string(files.warnings) + " problems.";
    }
    files_say(!ok, text);
}

// Runs a change, counting what it copies and the problems it meets.
template <class F> void files_copying(const char *done, const std::string &where, F fn)
{
    char err[1024] = "";
    int f0, d0, f1, d1;
    files.warnings = 0;
    cardimg_set_warn(files_warn);
    cardimg_counts(&f0, &d0);
    bool ok = fn(err, sizeof(err));
    cardimg_counts(&f1, &d1);
    cardimg_set_warn(nullptr);
    files_reload();
    files_done(ok, err, done, f1 - f0, d1 - d0, where);
}

// What a Replace question says of the names already there.
std::string files_clash(const std::vector<std::string> &names, int clash, const std::string &where)
{
    if (names.size() == 1)
        return names[0] + " is already in " + where + ", and will be replaced.";
    return files_count(clash, "of these is", "of these are") + " already in " + where + ", and will be replaced.";
}

void files_add(std::vector<std::string> paths)
{
    if (!files_can_write())
        return;
    for (auto &p : paths)
        while (p.size() > 1 && (p.back() == '/' || p.back() == '\\'))
            p.pop_back();
    int clash = 0;
    for (auto &p : paths)
        for (auto &e : files.entries)
            if (SDL_strcasecmp(e.name, base_name(p.c_str())) == 0)
                clash++;
    auto add = [paths]() {
        files_copying("Copied ", "", [&](char *err, size_t errlen) {
            bool ok = true;
            for (auto &p : paths)
                ok &= cardimg_add(p.c_str(), files.dir.c_str(), err, errlen);
            return ok;
        });
        for (auto &p : paths)
            files.selected.insert(base_name(p.c_str()));
    };
    std::vector<std::string> names;
    for (auto &p : paths)
        names.push_back(base_name(p.c_str()));
    if (clash)
        files_confirm(files_clash(names, clash, files.dir), "Replace", add);
    else
        add();
}

std::string host_join(const std::string &dir, const std::string &name)
{
    bool sep = !dir.empty() && (dir.back() == '/' || dir.back() == '\\');
    return dir + (sep ? "" : "/") + name;
}

void files_extract_to(const char *host_dir)
{
    std::vector<std::string> names(files.selected.begin(), files.selected.end());
    if (names.empty() || !files.mounted)
        return;
    std::string to = host_dir;
    int clash = 0;
    for (auto &n : names)
        clash += SDL_GetPathInfo(host_join(to, n).c_str(), nullptr);
    auto extract = [names, to]() {
        files_copying("Copied ", " to " + to, [&](char *err, size_t errlen) {
            bool ok = true;
            for (auto &n : names)
                ok &= cardimg_extract(files_path(n).c_str(), host_join(to, n).c_str(), err, errlen);
            return ok;
        });
    };
    if (clash)
        files_confirm(files_clash(names, clash, to), "Replace", extract);
    else
        extract();
}

void files_delete()
{
    std::vector<std::string> names(files.selected.begin(), files.selected.end());
    if (names.empty() || !files_can_write())
        return;
    int dirs = 0;
    for (auto &e : files.entries)
        dirs += e.dir && files.selected.count(e.name);
    std::string ask;
    if (names.size() == 1)
        ask = dirs ? "Delete the folder " + names[0] + " and everything in it from the card?"
                   : "Delete " + names[0] + " from the card?";
    else
        ask = "Delete these " + std::to_string(names.size()) + " items from the card?" +
              (dirs ? " Folders go with everything in them." : "");
    files_confirm(ask, "Delete",
                  [names]() {
                      char err[1024] = "";
                      int done = 0;
                      for (auto &n : names)
                          if (cardimg_remove(files_path(n).c_str(), err, sizeof(err)))
                              done++;
                          else
                              break;
                      files_reload();
                      if (err[0])
                          files_say(true, err);
                      else
                          files_say(false, "Deleted " + files_count(done, "item", "items") + ".");
                  });
}

void files_fill(const char *host_dir)
{
    files.new_fill = host_dir;
}

void files_create(const char *chosen)
{
    std::string path = chosen;
    // The save dialog asked before replacing what was chosen, but not the name with .img added.
    bool ask = false;
    if (!strchr(base_name(chosen), '.')) {
        path += ".img";
        ask = SDL_GetPathInfo(path.c_str(), nullptr);
    }
    if (picocalc_sim_machine_running() && picocalc_sim_opts.card_path && path == picocalc_sim_opts.card_path &&
        sdcard_present(picocalc_sim_picocalc.sd)) {
        files_say(true, "That image is in the PicoCalc: eject it before replacing it.");
        return;
    }
    auto make = [path]() {
        char err[1024] = "";
        files.warnings = 0;
        cardimg_set_warn(files_warn);
        bool made = cardimg_create(path.c_str(), (unsigned)files.new_mb, files.new_label, err, sizeof(err));
        bool ok = made;
        if (made && !files.new_fill.empty())
            ok = cardimg_add_contents(files.new_fill.c_str(), "/", err, sizeof(err));
        int nfiles, ndirs;
        cardimg_counts(&nfiles, &ndirs);
        if (made && !cardimg_close(err, sizeof(err)))
            made = ok = false;
        cardimg_set_warn(nullptr);
        if (!made) {
            // The image shown before is still there to go back to.
            files_reload();
            files_say(true, err);
            return;
        }
        files_open(path.c_str());
        files_done(ok, err, "Made a new card with ", nfiles, ndirs);
    };
    if (ask)
        files_confirm("Replace " + path + "?", "Replace", make);
    else
        make();
}

std::string files_size(uint64_t n)
{
    char s[32];
    if (n < 1024)
        snprintf(s, sizeof(s), "%u B", (unsigned)n);
    else if (n < 1024 * 1024)
        snprintf(s, sizeof(s), "%.1f KB", n / 1024.0);
    else if (n < 1024ull * 1024 * 1024)
        snprintf(s, sizeof(s), "%.1f MB", n / (1024.0 * 1024));
    else
        snprintf(s, sizeof(s), "%.1f GB", n / (1024.0 * 1024 * 1024));
    return s;
}

std::string files_date(time_t t)
{
    SDL_DateTime dt;
    if (t <= 0 || !SDL_TimeToDateTime(SDL_SECONDS_TO_NS((SDL_Time)t), &dt, true))
        return "";
    char s[32];
    snprintf(s, sizeof(s), "%04d-%02d-%02d %02d:%02d", dt.year, dt.month, dt.day, dt.hour, dt.minute);
    return s;
}

// Several files dropped at once arrive one event each, then one when the drop is over.
bool files_drop(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_DROP_BEGIN: files.dropped.clear(); return true;
    case SDL_EVENT_DROP_FILE: files.dropped.push_back(e->drop.data); return true;
    case SDL_EVENT_DROP_COMPLETE:
        if (!files.dropped.empty())
            files_add(files.dropped);
        files.dropped.clear();
        return true;
    }
    return false;
}

void files_select_click(size_t i)
{
    const std::string name = files.entries[i].name;
    ImGuiIO &io = ImGui::GetIO();
    auto at = std::find_if(files.entries.begin(), files.entries.end(),
                           [&](const cardimg_entry_t &e) { return files.anchor == e.name; });
    if (io.KeyShift && at != files.entries.end()) {
        size_t a = at - files.entries.begin(), lo = std::min(a, i), hi = std::max(a, i);
        if (!io.KeyCtrl)
            files.selected.clear();
        for (size_t k = lo; k <= hi; k++)
            files.selected.insert(files.entries[k].name);
        return;
    }
    if (io.KeyCtrl) {
        if (!files.selected.erase(name))
            files.selected.insert(name);
    } else {
        files.selected = {name};
    }
    files.anchor = name;
}

void files_start_rename()
{
    files.rename_from = *files.selected.begin();
    files.name_edit = files.rename_from;
    files.ask_name = true;
}

void files_name_popup()
{
    if (files.ask_name) {
        ImGui::OpenPopup("Name");
        files.ask_name = false;
    }
    if (!ImGui::BeginPopupModal("Name", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    if (files.rename_from.empty())
        ImGui::Text("New folder in %s", files.dir.c_str());
    else
        ImGui::Text("New name for %s", files.rename_from.c_str());
    ImGui::SetNextItemWidth(320 * content_scale);
    if (ImGui::IsWindowAppearing())
        ImGui::SetKeyboardFocusHere();
    bool enter = ImGui::InputText("##name", &files.name_edit, ImGuiInputTextFlags_EnterReturnsTrue);
    if ((ImGui::Button("OK") || enter) && !files.name_edit.empty()) {
        std::string to = files.name_edit;
        char err[1024] = "";
        if (to.find_first_of("/\\") != std::string::npos)
            snprintf(err, sizeof(err), "A name cannot hold / or \\.");
        else if (to != files.rename_from && files_can_write()) {
            if (files.rename_from.empty())
                cardimg_mkdir(files_path(to).c_str(), err, sizeof(err));
            else
                cardimg_rename(files_path(files.rename_from).c_str(), files_path(to).c_str(), err, sizeof(err));
        }
        files_reload();
        if (err[0]) {
            files_say(true, err);
        } else if (files.writable) {
            files.selected = {to};
            files.anchor = to;
            files.message.clear();
        }
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void files_confirm_popup()
{
    if (files.ask_confirm) {
        ImGui::OpenPopup("Are you sure?");
        files.ask_confirm = false;
    }
    if (!ImGui::BeginPopupModal("Are you sure?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::PushTextWrapPos(400 * content_scale);
    ImGui::TextUnformatted(files.confirm_text.c_str());
    ImGui::PopTextWrapPos();
    if (ImGui::Button(files.confirm_button.c_str())) {
        std::function<void()> fn = std::move(files.confirm_do);
        ImGui::CloseCurrentPopup();
        fn();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void files_new_popup()
{
    if (files.ask_new) {
        ImGui::OpenPopup("New SD card image");
        files.ask_new = false;
    }
    if (!ImGui::BeginPopupModal("New SD card image", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::SetNextItemWidth(160 * content_scale);
    ImGui::InputInt("Size in MB", &files.new_mb, 64, 1024);
    // Kept between 64 MB and SDHC's 32 GB only once typed, as 6 on the way to 64 would otherwise jump to 64.
    if (!ImGui::IsItemActive())
        files.new_mb = std::clamp(files.new_mb, 64, 32768);
    ImGui::SetNextItemWidth(160 * content_scale);
    ImGui::InputText("Label", files.new_label, sizeof(files.new_label));
    ImGui::SetNextItemWidth(320 * content_scale);
    ImGui::InputText("##fill", &files.new_fill);
    ImGui::SameLine();
    if (ImGui::Button("Folder..."))
        pick(PICK_FILES_FILL);
    ImGui::SameLine();
    ImGui::TextUnformatted("Contents");
    ImGui::PushTextWrapPos(440 * content_scale);
    note("What this folder holds goes on the new card's root, as picocalc-sim-mkcard does it. Leave it empty "
         "for an empty card.");
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Create...")) {
        ImGui::CloseCurrentPopup();
        pick(PICK_FILES_NEW);
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void files_keys()
{
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) || ImGui::IsAnyItemActive() ||
        ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
        return;
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace))
        files_up();
    if (ImGui::IsKeyPressed(ImGuiKey_Delete) && files.writable)
        files_delete();
    if (ImGui::IsKeyPressed(ImGuiKey_F2) && files.writable && files.selected.size() == 1)
        files_start_rename();
    if (ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_A))
        for (auto &e : files.entries)
            files.selected.insert(e.name);
    if (ImGui::IsKeyPressed(ImGuiKey_Enter) && files.selected.size() == 1)
        for (auto &e : files.entries)
            if (e.dir && files.selected.count(e.name)) {
                files_enter(e.name);
                break;
            }
}

void files_table()
{
    float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing() * 2;
    ImGuiTableFlags flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter |
                            ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("entries", 3, flags, ImVec2(0, -footer)))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 80 * content_scale);
    ImGui::TableSetupColumn("Modified", ImGuiTableColumnFlags_WidthFixed, 120 * content_scale);
    ImGui::TableHeadersRow();
    // Entries change under the loop when a folder is opened from it.
    std::string enter;
    ImGuiListClipper clip;
    clip.Begin((int)files.entries.size());
    while (clip.Step()) {
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
            const cardimg_entry_t &e = files.entries[i];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            bool sel = files.selected.count(e.name) != 0;
            std::string label = e.dir ? std::string(e.name) + "/" : e.name;
            if (ImGui::Selectable(label.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns))
                files_select_click(i);
            if (e.dir && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                enter = e.name;
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && !sel) {
                files.selected = {e.name};
                files.anchor = e.name;
            }
            if (ImGui::BeginPopupContextItem("entry")) {
                if (e.dir && ImGui::MenuItem("Open"))
                    enter = e.name;
                if (ImGui::MenuItem("Copy to a folder..."))
                    pick(PICK_FILES_EXTRACT);
                if (ImGui::MenuItem("Rename...", "F2", false, files.writable && files.selected.size() == 1))
                    files_start_rename();
                if (ImGui::MenuItem("Delete", "Del", false, files.writable))
                    files_delete();
                ImGui::EndPopup();
            }
            ImGui::TableSetColumnIndex(1);
            if (!e.dir)
                ImGui::TextUnformatted(files_size(e.size).c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(files_date(e.mtime).c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
    if (!enter.empty())
        files_enter(enter);
}

void files_contents()
{
    if (!files.chosen) {
        files.chosen = true;
        files.image = picocalc_sim_opts.card_path ? picocalc_sim_opts.card_path : store.card;
        files.dir = "/";
        files.selected.clear();
        files.message.clear();
        files_reload();
    }
    if (files_in_use() != files.in_use)
        files_reload();

    if (ImGui::Button("Open image..."))
        pick(PICK_FILES_IMAGE);
    ImGui::SameLine();
    if (ImGui::Button("New image..."))
        files.ask_new = true;
    if (files.mounted && files.in_use) {
        ImGui::SameLine();
        if (ImGui::Button("Eject from the PicoCalc")) {
            eject_card();
            files_reload();
        }
    } else if (files.mounted && !card_in()) {
        ImGui::SameLine();
        if (ImGui::Button("Insert in the PicoCalc")) {
            insert_card(files.image.c_str());
            files_reload();
        }
    }
    if (files.image.empty()) {
        note("No image is open. Open one, or make a new one, empty or from a folder.");
    } else {
        ImGui::TextUnformatted(files.image.c_str());
        if (files.mounted) {
            ImGui::TextDisabled("%s, FAT%d, %s with %s free", files.info.label[0] ? files.info.label : "No label",
                                files.info.fat_bits, files_size(files.info.total).c_str(),
                                files_size(files.info.free).c_str());
            if (files.in_use)
                note("The PicoCalc is using this card, so it can only be read here. Refresh shows what the firmware "
                     "has written to it since.");
            else if (!files.writable)
                note("The image file can only be read.");
        }
    }
    if (files.mounted) {
        ImGui::BeginDisabled(files.dir == "/");
        if (ImGui::Button("Up"))
            files_up();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Refresh"))
            files_reload();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(files.dir.c_str());
        files_table();
        ImGui::BeginDisabled(files.selected.empty());
        if (ImGui::Button("Copy to a folder..."))
            pick(PICK_FILES_EXTRACT);
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!files.writable);
        ImGui::SameLine();
        if (ImGui::Button("Add files..."))
            pick(PICK_FILES_ADD);
        ImGui::SameLine();
        if (ImGui::Button("Add a folder..."))
            pick(PICK_FILES_ADD_DIR);
        ImGui::SameLine();
        if (ImGui::Button("New folder")) {
            files.rename_from.clear();
            files.name_edit.clear();
            files.ask_name = true;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(files.selected.empty());
        if (ImGui::Button("Delete"))
            files_delete();
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        files_keys();
    }
    if (!files.message.empty()) {
        if (files.message_bad)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.4f, 1.0f));
        ImGui::TextWrapped("%s", files.message.c_str());
        if (files.message_bad)
            ImGui::PopStyleColor();
    } else if (files.mounted && files.writable) {
        note("Drop files or folders here to put them in this folder.");
    }
    files_name_popup();
    files_confirm_popup();
    files_new_popup();
    if (files_pick(prompt_kind))
        path_popup();
}

void files_closed()
{
    cardimg_close(nullptr, 0);
    files.chosen = false;
    files.mounted = false;
    files.entries.clear();
}

// The Debugger window: what it last read from the machine, which it reads again ten times a second
// while the machine runs and at once after anything it does.
struct debugger_t {
    picocalc_sim_dbg_status_t st{};
    int core = 0;
    std::vector<picocalc_sim_dbg_reg_t> regs;
    // The registers as they were when the machine last started running or stepping, to show which
    // changed.
    std::vector<uint32_t> before;
    std::vector<picocalc_sim_dbg_insn_t> code;
    std::vector<uint32_t> bps;
    // The calls that led to where the core is halted, the one chosen to show, or -1, and whether
    // to follow pc again once the machine moves, as showing a caller's code stops following it.
    std::vector<picocalc_sim_dbg_frame_t> calls;
    int frame = -1;
    bool follow_again = false;
    bool follow = true;
    uint32_t code_at = 0;
    int code_lines = 32;
    std::string code_goto, mem_goto = "20000000";
    uint32_t mem_at = 0x20000000;
    int mem_rows = 16;
    uint8_t mem[64 * 16];
    bool mem_ok[64 * 16];
    int view = 0;
    std::vector<picocalc_sim_dbg_row_t> rows;
    uint64_t read_ns = 0;
    bool stale = true;
    std::string message;
    int edit_reg = -1;
    bool edit_focus = false;
    uint32_t edit_byte = 0;
    std::string edit_text;
    std::vector<picocalc_sim_dbg_stop_t> stops;
    std::vector<picocalc_sim_dbg_hit_t> hits;
    uint64_t hit_seq = 0;
    // The Breakpoints tab's form for adding a stop; add_core is 0 for either core, else the core + 1.
    int add_kind = 1, add_access = 0, add_cond = 0, add_core = 0;
    bool add_log = false, add_once = false, add_focus = false;
    std::string add_where, add_len, add_value, add_first, add_last, add_if, add_message, add_after;
    // A tab to bring to the front on the next frame, or -1.
    int select_tab = -1;
    std::string sym_file;
    size_t sym_functions = 0, sym_variables = 0;
    // The Watch tab's expressions. text is the value as shown, and before its text when the
    // machine last moved on, so that what a step or run changed stands out.
    struct watch_t {
        std::string expr, text, before;
        int fmt = 0;
        bool ok = false, graph = false;
        uint32_t value = 0;
        uint64_t changed_ns = 0;
        std::vector<float> history;
    };
    std::vector<watch_t> watches;
    std::string watch_add;
    int edit_watch = -1;
    // The firmware whose setup debugger.ini keeps the window's breakpoints, stops and watches as, and
    // the lines last saved there. restore brings the saved setup back, as when the window opens;
    // skip takes the next lines as saved without writing them, as after a detach clears the stops.
    std::string setup_firmware, setup_note, setup_why;
    std::vector<std::string> setup_saved;
    bool setup_restore = true, setup_skip = false;
    // The profiler as last read, how many samples found the core at each instruction in code, and
    // the Profile tab's rows with how many samples there were when they were read and when.
    picocalc_sim_dbg_profile_t prof{};
    std::vector<uint64_t> code_samples;
    std::vector<picocalc_sim_dbg_profile_row_t> prof_rows;
    uint64_t prof_count = ~0ull, prof_ns = 0;
    // The Profile tab's choices for the next start, the text a function's name must hold, and
    // whether the window started the sampling that is going on, which closing it then stops.
    bool prof_calls = false, prof_mine = false;
    int prof_every = 1;
    std::string prof_filter;
    // The execution history as last read and when, the History tab's rows with the core and the
    // count of instructions they were read for, whether the list should go to its newest row, and
    // whether the window turned the recording on, which closing it then turns off.
    picocalc_sim_dbg_history_t hist{};
    std::vector<picocalc_sim_dbg_history_row_t> hist_rows;
    uint64_t hist_ns = 0, hist_count = ~0ull;
    int hist_core = -1;
    bool hist_bottom = false, hist_mine = false;
} dbgw;

enum { TAB_CODE, TAB_MEMORY, TAB_PERIPHERALS, TAB_BREAKPOINTS, TAB_WATCH, TAB_PROFILE, TAB_HISTORY };

const char *const watch_formats[] = {"Decimal and hex", "Hex", "Decimal", "Signed", "Character", "Float", "String"};
// The format each of those passes to picocalc_sim_dbg_format; a shows decimal with hex after.
const char watch_format_chars[] = "axudcfs";
// Each format as debugger.ini names it.
const char *const watch_format_words[] = {"auto", "hex", "decimal", "signed", "char", "float", "string"};

uint32_t debugger_reg(const char *name)
{
    for (auto &r : dbgw.regs)
        if (!strcmp(r.name, name))
            return r.value;
    return 0;
}

void debugger_setup_sync();

// How many samples the profiler has of a core, whatever the core was doing.
uint64_t debugger_samples(int core)
{
    return dbgw.prof.ran[core] + dbgw.prof.asleep[core] + dbgw.prof.stopped[core];
}

void debugger_read()
{
    picocalc_sim_dbg_status(&dbgw.st);
    char file[4096];
    dbgw.sym_functions = picocalc_sim_dbg_symbols_file(file, sizeof(file), &dbgw.sym_variables);
    dbgw.sym_file = file;
    dbgw.read_ns = picocalc_sim_mono_ns();
    dbgw.stale = false;
    if (!dbgw.st.ready)
        return;
    picocalc_sim_dbg_reg_t regs[80];
    int n = std::min(picocalc_sim_dbg_registers(dbgw.core, regs, 80), 80);
    dbgw.regs.assign(regs, regs + n);
    uint32_t pc = debugger_reg("pc");
    bool shown = false;
    for (size_t i = 0; i + 4 < dbgw.code.size() && !shown; i++)
        shown = dbgw.code[i].addr == pc;
    if (dbgw.follow && !shown)
        dbgw.code_at = picocalc_sim_dbg_back(dbgw.core, pc, dbgw.code_lines / 3);
    dbgw.code.resize((size_t)dbgw.code_lines);
    picocalc_sim_dbg_disassemble(dbgw.core, dbgw.code_at, dbgw.code_lines, dbgw.code.data());
    picocalc_sim_dbg_profile(&dbgw.prof);
    dbgw.code_samples.assign(dbgw.code.size(), 0);
    if (debugger_samples(dbgw.core)) {
        std::vector<uint32_t> addrs;
        for (auto &in : dbgw.code)
            addrs.push_back(in.addr);
        picocalc_sim_dbg_profile_at(dbgw.core, addrs.data(), (int)addrs.size(), dbgw.code_samples.data());
    }
    dbgw.calls.resize(64);
    n = dbgw.st.halted ? picocalc_sim_dbg_calls(dbgw.core, dbgw.calls.data(), 64) : 0;
    dbgw.calls.resize((size_t)n);
    if (dbgw.frame >= n)
        dbgw.frame = -1;
    uint32_t bps[64];
    n = std::min(picocalc_sim_dbg_breakpoints(bps, 64), 64);
    dbgw.bps.assign(bps, bps + n);
    picocalc_sim_dbg_peek(dbgw.core, dbgw.mem_at, dbgw.mem, dbgw.mem_ok, (size_t)dbgw.mem_rows * 16);
    dbgw.rows.resize(512);
    n = picocalc_sim_dbg_view(dbgw.view, dbgw.rows.data(), (int)dbgw.rows.size());
    if (n > (int)dbgw.rows.size()) {
        dbgw.rows.resize((size_t)n);
        n = picocalc_sim_dbg_view(dbgw.view, dbgw.rows.data(), n);
    }
    dbgw.rows.resize((size_t)std::min(n, (int)dbgw.rows.size()));
    static picocalc_sim_dbg_stop_t stops[128];
    n = std::min(picocalc_sim_dbg_stops(stops, 128), 128);
    dbgw.stops.assign(stops, stops + n);
    static picocalc_sim_dbg_hit_t hits[256];
    while ((n = picocalc_sim_dbg_hits(dbgw.hit_seq, hits, 256)) > 0) {
        dbgw.hits.insert(dbgw.hits.end(), hits, hits + n);
        dbgw.hit_seq = hits[n - 1].seq;
    }
    if (dbgw.hits.size() > 2048)
        dbgw.hits.erase(dbgw.hits.begin(), dbgw.hits.end() - 2048);
    for (auto &w : dbgw.watches) {
        char fmt = watch_format_chars[w.fmt], text[200];
        uint32_t v = 0;
        bool ok = picocalc_sim_dbg_format(dbgw.core, w.expr.c_str(), fmt == 'a' ? 'u' : fmt, &v, text, sizeof(text));
        std::string shown = text;
        if (ok && fmt == 'a') {
            char hex[16];
            snprintf(hex, sizeof(hex), " (0x%x)", v);
            shown += hex;
        }
        if (ok && w.ok && shown != w.text)
            w.changed_ns = dbgw.read_ns;
        // While halted, only a change adds to the graph, so that time stands still on it too.
        if (ok && (!dbgw.st.halted || !w.ok || v != w.value)) {
            float f = fmt == 'd' ? (float)(int32_t)v : (float)v;
            if (fmt == 'f')
                memcpy(&f, &v, sizeof(f));
            w.history.push_back(f);
            if (w.history.size() > 600)
                w.history.erase(w.history.begin(), w.history.end() - 600);
        }
        w.ok = ok;
        w.value = v;
        w.text = shown;
    }
    debugger_setup_sync();
}

void debugger_add_watch(const std::string &expr)
{
    dbgw.watches.push_back({});
    dbgw.watches.back().expr = expr;
    dbgw.stale = true;
}

std::vector<std::string> debugger_setup_lines()
{
    std::vector<std::string> lines;
    for (auto &st : dbgw.stops)
        lines.push_back(st.command);
    for (auto &w : dbgw.watches)
        lines.push_back(std::string("show ") + watch_format_words[w.fmt] + (w.graph ? "+graph " : " ") + w.expr);
    return lines;
}

// Puts the setup saved for the firmware in place of the window's own; false if it has none.
bool debugger_restore(const std::string &firmware)
{
    char **lines;
    int n = picocalc_sim_setup_get(firmware.c_str(), &lines);
    if (!n)
        return false;
    static picocalc_sim_dbg_stop_t old[128];
    int nold = std::min(picocalc_sim_dbg_stops(old, 128), 128);
    for (int i = 0; i < nold; i++)
        picocalc_sim_dbg_remove_stop(&old[i]);
    dbgw.watches.clear();
    dbgw.edit_watch = -1;
    int stops = 0;
    std::string failed;
    for (int i = 0; i < n; i++) {
        std::string line = lines[i];
        if (line.rfind("show ", 0) == 0) {
            size_t sp = line.find(' ', 5);
            if (sp == std::string::npos)
                continue;
            std::string fmt = line.substr(5, sp - 5);
            bool graph = fmt.size() > 6 && fmt.compare(fmt.size() - 6, 6, "+graph") == 0;
            if (graph)
                fmt.resize(fmt.size() - 6);
            debugger_add_watch(line.substr(sp + 1));
            dbgw.watches.back().graph = graph;
            for (int f = 0; f < IM_ARRAYSIZE(watch_format_words); f++)
                if (fmt == watch_format_words[f])
                    dbgw.watches.back().fmt = f;
            continue;
        }
        char out[512];
        if (picocalc_sim_dbg_command(line.c_str(), out, sizeof(out)))
            stops++;
        else
            failed = "\"" + line + "\": " + out;
    }
    picocalc_sim_setup_free(lines, n);
    size_t slash = firmware.find_last_of("/\\");
    std::string name = slash == std::string::npos ? firmware : firmware.substr(slash + 1);
    dbgw.setup_note = "Set " + std::to_string(stops) + (stops == 1 ? " breakpoint or stop" : " breakpoints and stops") +
                      " and " + std::to_string(dbgw.watches.size()) + (dbgw.watches.size() == 1 ? " watch" : " watches") +
                      " as they were when " + name + " was last debugged.";
    dbgw.message = failed.empty() ? "" : "Could not set " + failed;
    dbgw.stale = true;
    return true;
}

// Keeps debugger.ini in step with the window, and brings back the setup saved for a firmware when
// the window opens or the firmware changes. With nothing saved for it, the window keeps its own but
// saves it for that firmware only once it changes, so that a firmware seen for a moment, such as a
// loader starting an app, does not take the app's setup.
void debugger_setup_sync()
{
    char firmware[4096], why[512];
    picocalc_sim_dbg_firmware(firmware, sizeof(firmware), why, sizeof(why));
    dbgw.setup_why = why;
    if (!firmware[0]) {
        dbgw.setup_firmware.clear();
        return;
    }
    if (dbgw.setup_restore || dbgw.setup_firmware != firmware) {
        debugger_restore(firmware);
        dbgw.setup_skip = true;
        dbgw.setup_firmware = firmware;
        dbgw.setup_restore = false;
        dbgw.setup_saved.clear();
        return;
    }
    std::vector<std::string> lines = debugger_setup_lines();
    if (dbgw.setup_skip) {
        dbgw.setup_skip = false;
        dbgw.setup_saved = lines;
    } else if (lines != dbgw.setup_saved) {
        std::vector<const char *> ptrs;
        for (auto &l : lines)
            ptrs.push_back(l.c_str());
        picocalc_sim_setup_put(firmware, ptrs.data(), (int)ptrs.size());
        dbgw.setup_saved = lines;
        dbgw.setup_note.clear();
    }
}

// Remembers the registers before the machine moves on, so that those it changes stand out after.
void debugger_moving()
{
    dbgw.before.clear();
    for (auto &r : dbgw.regs)
        dbgw.before.push_back(r.value);
    for (auto &w : dbgw.watches)
        w.before = w.text;
    dbgw.frame = -1;
    if (dbgw.follow_again)
        dbgw.follow = true;
    dbgw.follow_again = false;
    dbgw.stale = true;
    dbgw.message.clear();
}

bool debugger_has_bp(uint32_t addr)
{
    return std::find(dbgw.bps.begin(), dbgw.bps.end(), addr) != dbgw.bps.end();
}

// How the Code tab marks the window's breakpoints at addr: none, all disabled, only logging, or
// halting.
enum { BP_NONE, BP_DISABLED, BP_LOGS, BP_HALTS };

int debugger_bp_state(uint32_t addr)
{
    int state = BP_NONE;
    for (auto &s : dbgw.stops)
        if (s.kind == PICOCALC_SIM_STOP_CODE && s.addr == addr)
            state = std::max(state, (int)(!s.enabled ? BP_DISABLED : s.log ? BP_LOGS : BP_HALTS));
    return state;
}

void debugger_show_code(uint32_t addr)
{
    dbgw.code_at = picocalc_sim_dbg_back(dbgw.core, addr & ~1u, dbgw.code_lines / 3);
    dbgw.follow = dbgw.follow_again = false;
    dbgw.stale = true;
    dbgw.select_tab = TAB_CODE;
}

void debugger_show_memory(uint32_t addr)
{
    dbgw.mem_at = addr & ~15u;
    char hex[16];
    snprintf(hex, sizeof(hex), "%08x", addr);
    dbgw.mem_goto = hex;
    dbgw.stale = true;
    dbgw.select_tab = TAB_MEMORY;
}

void debugger_toggle_bp(uint32_t addr)
{
    if (!picocalc_sim_dbg_breakpoint(addr, !debugger_has_bp(addr)))
        dbgw.message = "No room for another breakpoint.";
    dbgw.stale = true;
}

// Gives a stop command as the window, saying why it failed if it did.
bool debugger_stop_command(const char *fmt, ...)
{
    char line[512], out[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    bool ok = picocalc_sim_dbg_command(line, out, sizeof(out));
    if (ok)
        dbgw.message.clear();
    else
        dbgw.message = out;
    dbgw.stale = true;
    return ok;
}

void debugger_load_symbols(const char *path)
{
    char out[512];
    if (picocalc_sim_dbg_load_symbols(path, out, sizeof(out)))
        dbgw.message.clear();
    else
        dbgw.message = out;
    dbgw.stale = true;
}

// Reads an address the user typed, saying why one could not be used.
bool debugger_address(const std::string &text, uint32_t *addr)
{
    char err[256];
    if (picocalc_sim_dbg_eval(dbgw.core, text.c_str(), true, addr, err, sizeof(err)))
        return true;
    dbgw.message = err;
    return false;
}

void debugger_toolbar()
{
    const picocalc_sim_dbg_status_t &st = dbgw.st;
    bool keys = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput;
    ImGui::BeginDisabled(!st.ready);
    if (st.halted) {
        if (ImGui::Button("Run") || (keys && ImGui::IsKeyPressed(ImGuiKey_F5, false))) {
            debugger_moving();
            picocalc_sim_dbg_run();
        }
        tip("Lets the machine run on (F5)");
    } else {
        if (ImGui::Button("Halt") || (keys && ImGui::IsKeyPressed(ImGuiKey_F5, false))) {
            debugger_moving();
            picocalc_sim_dbg_halt();
        }
        tip("Stops both cores, which makes this window the machine's debugger (F5)");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!st.halted);
    if (ImGui::Button("Step") ||
        (st.halted && keys && !ImGui::GetIO().KeyShift && ImGui::IsKeyPressed(ImGuiKey_F11, false))) {
        debugger_moving();
        picocalc_sim_dbg_step(dbgw.core);
    }
    tip("Runs one instruction on the core shown (F11)");
    ImGui::SameLine();
    if (ImGui::Button("Step over") || (st.halted && keys && ImGui::IsKeyPressed(ImGuiKey_F10, false))) {
        debugger_moving();
        picocalc_sim_dbg_step_over(dbgw.core);
    }
    tip("Runs one instruction, or a whole call until it returns (F10)");
    ImGui::SameLine();
    ImGui::BeginDisabled(!st.halted || dbgw.calls.size() < 2);
    if (ImGui::Button("Step out") ||
        (st.halted && keys && ImGui::IsKeyChordPressed(ImGuiMod_Shift | ImGuiKey_F11) && dbgw.calls.size() > 1)) {
        debugger_moving();
        if (!picocalc_sim_dbg_step_out(dbgw.core))
            dbgw.message = "The function's caller could not be found.";
    }
    ImGui::EndDisabled();
    tip("Runs until the function the core is in returns to its caller (Shift+F11)");
    ImGui::EndDisabled();
    for (int c = 0; c < 2; c++) {
        ImGui::SameLine();
        char label[16];
        snprintf(label, sizeof(label), "Core %d", c);
        if (ImGui::RadioButton(label, dbgw.core == c)) {
            dbgw.core = c;
            dbgw.follow = true;
            dbgw.follow_again = false;
            dbgw.frame = -1;
            dbgw.before.clear();
            dbgw.stale = true;
        }
    }
    ImGui::EndDisabled();
    if (st.attached) {
        ImGui::SameLine();
        if (ImGui::Button("Detach")) {
            picocalc_sim_dbg_detach();
            dbgw.setup_skip = true;
            dbgw.stale = true;
        }
        tip("Takes away this window's breakpoints and stops, lets the machine run, and makes a BKPT raise "
            "a HardFault again");
    }
    ImGui::SameLine();
    if (ImGui::Button("Symbols..."))
        pick(PICK_SYMBOLS);
    if (dbgw.sym_file.empty())
        tip("Loads the firmware's ELF file for its function and variable names, as for an app a loader "
            "flashed from the SD card. An ELF file beside a UF2, with the same name, is read when the UF2 is "
            "flashed");
    else
        tip((std::to_string(dbgw.sym_functions) + " functions and " + std::to_string(dbgw.sym_variables) +
             " variables from " + dbgw.sym_file + ". Loads another ELF file in its place")
                .c_str());

    if (!st.ready) {
        ImGui::TextUnformatted("No machine is running.");
    } else if (st.halted && st.stop[0]) {
        ImGui::TextWrapped("Halted: %s", st.stop);
    } else if (st.halted) {
        const char *at = strstr(st.core[st.stop_core], " at ");
        at = at ? at + 4 : st.core[st.stop_core];
        if (st.why)
            ImGui::Text("Halted: core %d reached a %s at %s", st.stop_core, st.why, at);
        else
            ImGui::Text("Halted: core %d at %s", st.stop_core, at);
    } else {
        ImGui::Text("Running: core 0 %s; core 1 %s", st.core[0], st.core[1]);
    }
    if (st.attached)
        note("Attached as the machine's debugger: a BKPT halts the machine.");
    else
        note("Watching: a BKPT raises a HardFault. Halting, stepping or setting a breakpoint or stop makes this "
             "window the machine's debugger.");
    if (st.gdb)
        note("A debugger on the GDB server is attached too.");
    if (st.ready && dbgw.sym_file.empty())
        note("No function or variable names: Symbols... loads the firmware's ELF file.");
    if (!dbgw.setup_note.empty())
        note(dbgw.setup_note.c_str());
    if (!dbgw.setup_why.empty() && (!dbgw.stops.empty() || !dbgw.watches.empty()))
        note(("Breakpoints, stops and watches are not kept for next time: " + dbgw.setup_why +
              ". Loading the firmware's ELF file with Symbols... keeps them under that file.")
                 .c_str());
    if (!dbgw.message.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.4f, 1.0f));
        ImGui::TextWrapped("%s", dbgw.message.c_str());
        ImGui::PopStyleColor();
    }
}

// The call stack under the registers: a click on a frame shows its code.
void debugger_calls()
{
    ImGui::BeginChild("calls", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::TextDisabled("Calls");
    tip("The calls that led to where the core is halted, found from each function's instructions and "
        "the ELF file's call frame information, or guessed from return addresses on the stack");
    for (size_t i = 0; i < dbgw.calls.size(); i++) {
        const picocalc_sim_dbg_frame_t &f = dbgw.calls[i];
        if (f.how == 'e' && i > 0)
            ImGui::TextDisabled("  %s interrupted:", dbgw.calls[i - 1].handler);
        char label[160];
        snprintf(label, sizeof(label), "#%-2d %08x  %s%s", (int)i, f.pc, f.where, f.how == 's' ? " ?" : "");
        ImGui::PushID((int)i);
        if (f.how == 's')
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        if (ImGui::Selectable(label, dbgw.frame == (int)i || (dbgw.frame < 0 && i == 0))) {
            dbgw.frame = (int)i;
            bool following = dbgw.follow || dbgw.follow_again;
            if (i == 0 && following) {
                dbgw.follow = true;
                dbgw.follow_again = false;
                dbgw.code_at = picocalc_sim_dbg_back(dbgw.core, f.pc, dbgw.code_lines / 3);
                dbgw.stale = true;
            } else {
                debugger_show_code(f.pc);
                dbgw.follow_again = following;
            }
        }
        if (f.how == 's')
            ImGui::PopStyleColor();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("sp %08x%s%s", f.sp,
                              f.how == 's' ? "\nA return address found on the stack, which may be left from an earlier call" : "",
                              f.how == 'p' ? "\nFound from the function's own instructions" : "");
        ImGui::PopID();
    }
    ImGui::EndChild();
}

void debugger_code()
{
    float em = ImGui::GetFontSize();
    ImGui::BeginChild("code", ImVec2(-25 * em, 0), ImGuiChildFlags_Borders);
    ImGui::SetNextItemWidth(16 * em);
    if (ImGui::InputTextWithHint("##goto", "address or function", &dbgw.code_goto,
                                 ImGuiInputTextFlags_EnterReturnsTrue)) {
        uint32_t addr;
        if (debugger_address(dbgw.code_goto, &addr)) {
            dbgw.code_at = addr & ~1u;
            dbgw.follow = dbgw.follow_again = false;
            dbgw.message.clear();
        }
        dbgw.stale = true;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Follow pc", &dbgw.follow)) {
        dbgw.follow_again = false;
        dbgw.stale = true;
    }
    tip("Keeps the instruction the core is at in view");
    float line = ImGui::GetTextLineHeightWithSpacing();
    int lines = std::max(4, (int)(ImGui::GetContentRegionAvail().y / line) - 1);
    if (lines != dbgw.code_lines) {
        dbgw.code_lines = lines;
        dbgw.stale = true;
    }
    uint32_t pc = debugger_reg("pc");
    // With samples from the profiler, each instruction shows its share of the core's time.
    uint64_t sampled = debugger_samples(dbgw.core);
    if (ImGui::BeginTable(sampled ? "insns with shares" : "insns", sampled ? 5 : 4,
                          ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX)) {
        ImGui::TableSetupColumn("bp", ImGuiTableColumnFlags_WidthFixed, 2.5f * em);
        ImGui::TableSetupColumn("addr");
        ImGui::TableSetupColumn("raw");
        if (sampled)
            ImGui::TableSetupColumn("share", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("100.00%").x);
        ImGui::TableSetupColumn("insn", ImGuiTableColumnFlags_WidthStretch);
        int shown = 0;
        for (auto &in : dbgw.code) {
            if (shown++ >= dbgw.code_lines)
                break;
            size_t line_index = (size_t)(&in - dbgw.code.data());
            ImGui::PushID((int)in.addr);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool at_pc = in.addr == pc && dbgw.st.ready;
            bool at_frame = dbgw.frame > 0 && in.addr == dbgw.calls[(size_t)dbgw.frame].pc;
            ImVec2 cell = ImGui::GetCursorScreenPos();
            ImGui::Selectable("##row", at_pc || at_frame,
                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap);
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && ImGui::GetMousePos().x < cell.x + 2.5f * em)
                debugger_toggle_bp(in.addr);
            if (ImGui::BeginPopupContextItem("line")) {
                if (ImGui::MenuItem(debugger_has_bp(in.addr) ? "Clear breakpoint" : "Set breakpoint"))
                    debugger_toggle_bp(in.addr);
                if (ImGui::MenuItem("Breakpoint with a condition or message...")) {
                    char hex[16];
                    snprintf(hex, sizeof(hex), "%08x", in.addr);
                    dbgw.add_kind = 0;
                    dbgw.add_where = hex;
                    dbgw.add_if.clear();
                    dbgw.add_message.clear();
                    dbgw.add_after.clear();
                    dbgw.add_log = dbgw.add_once = false;
                    dbgw.add_core = 0;
                    dbgw.add_focus = true;
                    dbgw.select_tab = TAB_BREAKPOINTS;
                }
                if (ImGui::MenuItem("Run to here", nullptr, false, dbgw.st.ready)) {
                    debugger_moving();
                    picocalc_sim_dbg_run_to(in.addr);
                }
                if (ImGui::MenuItem("Show in memory"))
                    debugger_show_memory(in.addr);
                ImGui::EndPopup();
            }
            ImGui::SameLine(0, 0);
            ImGui::SetCursorScreenPos(cell);
            int bp = debugger_bp_state(in.addr);
            if (bp != BP_NONE) {
                ImVec2 c(cell.x + 0.6f * em, cell.y + 0.5f * ImGui::GetTextLineHeight());
                ImDrawList *dl = ImGui::GetWindowDrawList();
                ImU32 red = IM_COL32(220, 60, 50, 255);
                float r = 0.35f * em;
                if (bp == BP_DISABLED)
                    dl->AddCircle(c, r, red, 0, 0.12f * em);
                else if (bp == BP_LOGS)
                    dl->AddQuadFilled(ImVec2(c.x, c.y - r * 1.2f), ImVec2(c.x + r * 1.2f, c.y), ImVec2(c.x, c.y + r * 1.2f),
                                      ImVec2(c.x - r * 1.2f, c.y), red);
                else
                    dl->AddCircleFilled(c, r, red);
                if (ImGui::IsMouseHoveringRect(cell, ImVec2(cell.x + 1.2f * em, cell.y + ImGui::GetTextLineHeight()))) {
                    std::string text;
                    for (auto &s : dbgw.stops)
                        if (s.kind == PICOCALC_SIM_STOP_CODE && s.addr == in.addr) {
                            if (!text.empty())
                                text += "\n";
                            text += std::string(s.enabled ? "" : "Disabled: ") + s.when + "; " +
                                    (s.log ? (s.message[0] ? std::string("logs \"") + s.message + "\"" : "logs")
                                           : "halts");
                        }
                    ImGui::SetTooltip("%s", text.c_str());
                }
            }
            ImGui::SetCursorScreenPos(ImVec2(cell.x + 1.2f * em, cell.y));
            if (at_frame && !at_pc) {
                ImGui::TextDisabled(">");
                ImGui::SetItemTooltip("Where frame #%d returns to", dbgw.frame);
            } else {
                ImGui::TextUnformatted(at_pc ? ">" : " ");
            }
            ImGui::TableNextColumn();
            if (in.label[0]) {
                ImGui::TextDisabled("%08x", in.addr);
                ImGui::SetItemTooltip("%s", in.label);
            } else {
                ImGui::Text("%08x", in.addr);
            }
            ImGui::TableNextColumn();
            if (in.len == 4)
                ImGui::TextDisabled("%04x %04x", in.hw[0], in.hw[1]);
            else
                ImGui::TextDisabled("%04x     ", in.hw[0]);
            if (sampled) {
                ImGui::TableNextColumn();
                uint64_t n = line_index < dbgw.code_samples.size() ? dbgw.code_samples[line_index] : 0;
                if (n) {
                    double share = 100.0 * (double)n / (double)sampled;
                    if (share >= 0.005)
                        ImGui::Text("%6.2f%%", share);
                    else
                        ImGui::TextDisabled(" <0.01%%");
                    ImGui::SetItemTooltip("%llu of the %llu samples of core %d found it here", (unsigned long long)n,
                                          (unsigned long long)sampled, dbgw.core);
                }
            }
            ImGui::TableNextColumn();
            std::string text = in.text;
            std::replace(text.begin(), text.end(), '\t', ' ');
            if (in.label[0]) {
                ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "<%s>", in.label);
                ImGui::SameLine();
            }
            ImGui::TextUnformatted(text.c_str());
            if (in.comment[0]) {
                ImGui::SameLine();
                ImGui::TextDisabled("@ %s", in.comment);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    float wheel = ImGui::GetIO().MouseWheel;
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && wheel != 0 && !dbgw.code.empty()) {
        dbgw.follow = false;
        if (wheel < 0)
            dbgw.code_at = dbgw.code[std::min<size_t>(3, dbgw.code.size() - 1)].addr;
        else
            dbgw.code_at = picocalc_sim_dbg_back(dbgw.core, dbgw.code_at, 3);
        dbgw.stale = true;
    }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginGroup();
    float row = ImGui::GetTextLineHeightWithSpacing(), avail = ImGui::GetContentRegionAvail().y;
    size_t rows = dbgw.calls.size();
    for (size_t i = 1; i < dbgw.calls.size(); i++)
        rows += dbgw.calls[i].how == 'e';
    float calls_h = dbgw.calls.empty() ? 0
                                       : std::min(0.45f * avail, ((float)rows + 2.5f) * row +
                                                                     2 * ImGui::GetStyle().WindowPadding.y);
    ImGui::BeginChild("regs", ImVec2(0, calls_h > 0 ? avail - calls_h - ImGui::GetStyle().ItemSpacing.y : 0),
                      ImGuiChildFlags_Borders);
    bool fp_open = true;
    if (ImGui::BeginTable("regs", 2, ImGuiTableFlags_SizingFixedFit)) {
        for (size_t i = 0; i < dbgw.regs.size(); i++) {
            const picocalc_sim_dbg_reg_t &r = dbgw.regs[i];
            if (r.fp && (i == 0 || !dbgw.regs[i - 1].fp)) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                fp_open = ImGui::TreeNodeEx("Floating point", ImGuiTreeNodeFlags_SpanAllColumns |
                                                                  ImGuiTreeNodeFlags_NoTreePushOnOpen);
            }
            if (r.fp && !fp_open)
                continue;
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.name);
            ImGui::TableNextColumn();
            if (dbgw.edit_reg == (int)i) {
                ImGui::SetNextItemWidth(7 * em);
                if (dbgw.edit_focus) {
                    ImGui::SetKeyboardFocusHere();
                    dbgw.edit_focus = false;
                }
                if (ImGui::InputText("##edit", &dbgw.edit_text,
                                     ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue)) {
                    uint32_t v = (uint32_t)strtoul(dbgw.edit_text.c_str(), nullptr, 16);
                    if (!picocalc_sim_dbg_write_register(dbgw.core, r.id, v))
                        dbgw.message = "The register could not be written.";
                    dbgw.edit_reg = -1;
                    dbgw.stale = true;
                } else if (ImGui::IsItemDeactivated()) {
                    dbgw.edit_reg = -1;
                }
            } else {
                bool changed = dbgw.st.halted && i < dbgw.before.size() && dbgw.before[i] != r.value;
                if (changed)
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%08x", r.value);
                else
                    ImGui::Text("%08x", r.value);
                if (dbgw.st.halted && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
                    char hex[16];
                    snprintf(hex, sizeof(hex), "%08x", r.value);
                    dbgw.edit_text = hex;
                    dbgw.edit_reg = (int)i;
                    dbgw.edit_focus = true;
                }
                if (r.fp && strcmp(r.name, "fpscr")) {
                    float f;
                    memcpy(&f, &r.value, sizeof(f));
                    ImGui::SetItemTooltip("%g", (double)f);
                } else if (!strcmp(r.name, "xpsr")) {
                    ImGui::SetItemTooltip("N=%u Z=%u C=%u V=%u Q=%u, exception %u", r.value >> 31, (r.value >> 30) & 1,
                                          (r.value >> 29) & 1, (r.value >> 28) & 1, (r.value >> 27) & 1, r.value & 0x1ff);
                } else {
                    char sym[96];
                    if (*picocalc_sim_dbg_symbol(r.value, sym, sizeof(sym)))
                        ImGui::SetItemTooltip("%s", sym);
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (dbgw.st.halted)
        note("Double-click a value to change it.");
    ImGui::EndChild();
    if (calls_h > 0)
        debugger_calls();
    ImGui::EndGroup();
}

void debugger_memory()
{
    float em = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(16 * em);
    if (ImGui::InputTextWithHint("##at", "address or &variable", &dbgw.mem_goto,
                                 ImGuiInputTextFlags_EnterReturnsTrue)) {
        uint32_t addr;
        if (debugger_address(dbgw.mem_goto, &addr)) {
            dbgw.mem_at = addr & ~15u;
            dbgw.message.clear();
        }
        dbgw.stale = true;
    }
    tip("Such as 20000000 (a bare number is hex here), &counter, sp or *ptr. As in C, a variable's name alone "
        "gives its value, which is the address to show only for a pointer");
    ImGui::SameLine();
    note("Click a byte to change it, or right-click it to watch it. Registers that a read would change, such as a "
         "FIFO's, show as ??.");
    ImGui::BeginChild("bytes", ImVec2(0, 0), ImGuiChildFlags_Borders);
    float line = ImGui::GetTextLineHeightWithSpacing();
    int rows = std::clamp((int)(ImGui::GetContentRegionAvail().y / line), 1, 64);
    if (rows != dbgw.mem_rows) {
        dbgw.mem_rows = rows;
        dbgw.stale = true;
    }
    float cw = ImGui::CalcTextSize("0").x;
    for (int r = 0; r < dbgw.mem_rows; r++) {
        uint32_t base = dbgw.mem_at + 16u * (uint32_t)r;
        ImGui::Text("%08x ", base);
        for (int b = 0; b < 16; b++) {
            int i = r * 16 + b;
            ImGui::SameLine(0, b == 8 ? 2 * cw : cw);
            if (dbgw.mem_ok[i]) {
                char text[16];
                snprintf(text, sizeof(text), "%02x##%d", dbgw.mem[i], i);
                if (ImGui::Selectable(text, false, 0, ImVec2(2 * cw, 0))) {
                    dbgw.edit_byte = base + (uint32_t)b;
                    char hex[8];
                    snprintf(hex, sizeof(hex), "%02x", dbgw.mem[i]);
                    dbgw.edit_text = hex;
                    ImGui::OpenPopup("byte");
                }
                if (ImGui::BeginPopupContextItem()) {
                    uint32_t addr = base + (uint32_t)b;
                    // A word watch for an aligned word, since most variables are one.
                    int len = addr % 4 ? 1 : 4;
                    char label[48];
                    snprintf(label, sizeof(label), "Halt on writes to %08x (%d byte%s)", addr, len, len > 1 ? "s" : "");
                    bool halt = ImGui::MenuItem(label);
                    snprintf(label, sizeof(label), "Log writes to %08x (%d byte%s)", addr, len, len > 1 ? "s" : "");
                    bool log = ImGui::MenuItem(label);
                    if (halt || log)
                        debugger_stop_command("watch %08x %d write%s", addr, len, log ? " log" : "");
                    if (ImGui::MenuItem("Add to Watch")) {
                        // A variable of 1, 2 or 4 bytes that starts here goes in by name.
                        char name[96], expr[48];
                        bool reg;
                        uint32_t at;
                        int size;
                        picocalc_sim_dbg_symbol(addr, name, sizeof(name));
                        if (name[0] && !strchr(name, '+') &&
                            picocalc_sim_dbg_place(dbgw.core, name, &reg, &at, &size, expr, sizeof(expr)) && !reg &&
                            at == addr) {
                            debugger_add_watch(name);
                        } else {
                            snprintf(expr, sizeof(expr), "%s(0x%08x)", len == 4 ? "word" : "byte", addr);
                            debugger_add_watch(expr);
                        }
                        dbgw.select_tab = TAB_WATCH;
                    }
                    ImGui::EndPopup();
                }
            } else {
                ImGui::TextDisabled("??");
            }
        }
        ImGui::SameLine(0, 2 * cw);
        char ascii[17];
        for (int b = 0; b < 16; b++) {
            uint8_t c = dbgw.mem[r * 16 + b];
            ascii[b] = dbgw.mem_ok[r * 16 + b] && c >= 32 && c < 127 ? (char)c : '.';
        }
        ascii[16] = 0;
        ImGui::TextUnformatted(ascii);
    }
    if (ImGui::BeginPopup("byte")) {
        ImGui::Text("%08x", dbgw.edit_byte);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(4 * em);
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        if (ImGui::InputText("##byte", &dbgw.edit_text,
                             ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue)) {
            uint8_t v = (uint8_t)strtoul(dbgw.edit_text.c_str(), nullptr, 16);
            if (!picocalc_sim_dbg_poke(dbgw.core, dbgw.edit_byte, &v, 1))
                dbgw.message = "The byte could not be written: flash changes only when a UF2 is flashed.";
            dbgw.stale = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    float wheel = ImGui::GetIO().MouseWheel;
    if (ImGui::IsWindowHovered() && wheel != 0) {
        dbgw.mem_at += wheel < 0 ? 64u : (uint32_t)-64;
        dbgw.stale = true;
    }
    ImGui::EndChild();
}

void debugger_peripherals()
{
    float em = ImGui::GetFontSize();
    const char *names[32];
    int count = std::min(picocalc_sim_dbg_views(names, 32), 32);
    ImGui::BeginChild("views", ImVec2(8 * em, 0), ImGuiChildFlags_Borders);
    for (int i = 0; i < count; i++)
        if (ImGui::Selectable(names[i], dbgw.view == i)) {
            dbgw.view = i;
            dbgw.stale = true;
        }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("rows", ImVec2(0, 0), ImGuiChildFlags_Borders);
    // The value column is only as wide as the values that have a note beside them. A value with no
    // note, such as a list of active exceptions, runs on into the empty note column instead of
    // pushing every note to the right.
    float value_w = 0;
    for (auto &r : dbgw.rows)
        if (r.note[0])
            value_w = std::max(value_w, ImGui::CalcTextSize(r.value).x);
    float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::BeginTable("rows", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_NoClip)) {
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, value_w);
        ImGui::TableSetupColumn("Note", ImGuiTableColumnFlags_WidthStretch);
        for (auto &r : dbgw.rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (r.depth == 0) {
                ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "%s", r.name);
            } else {
                ImGui::Indent(r.depth * em);
                ImGui::TextUnformatted(r.name);
                ImGui::Unindent(r.depth * em);
            }
            ImGui::TableNextColumn();
            if (r.note[0]) {
                ImGui::TextUnformatted(r.value);
            } else {
                ImGui::PushTextWrapPos(right - ImGui::GetWindowPos().x + ImGui::GetScrollX());
                ImGui::TextWrapped("%s", r.value);
                ImGui::PopTextWrapPos();
            }
            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", r.note);
            ImGui::PopStyleColor();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

const char *const stop_kinds[] = {"Code breakpoint", "Data watch",     "SD card write", "SD card read",
                                  "Network connect", "Fault",          "Stack overflow", "Null pointer"};

// Composes the command for what the form holds and adds the stop.
void debugger_add_stop()
{
    auto trim = [](const std::string &s) {
        size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    std::string where = trim(dbgw.add_where), len = trim(dbgw.add_len), value = trim(dbgw.add_value);
    std::string first = trim(dbgw.add_first), last = trim(dbgw.add_last), after = trim(dbgw.add_after);
    // The options every kind takes; a breakpoint's log goes last, as it takes the rest of the line.
    std::string opts;
    bool on_core = dbgw.add_kind == 0 || dbgw.add_kind == 1 || dbgw.add_kind >= 5;
    if (on_core && dbgw.add_core)
        opts += " core " + std::to_string(dbgw.add_core - 1);
    if (!after.empty())
        opts += " after " + after;
    if (dbgw.add_once)
        opts += " once";
    if (dbgw.add_log)
        opts += " log";
    switch (dbgw.add_kind) {
    case 0: {
        if (where.empty()) {
            dbgw.message = "A breakpoint needs an address or a function.";
            return;
        }
        std::string cond = trim(dbgw.add_if), message = trim(dbgw.add_message);
        if (!cond.empty())
            cond = " if " + cond;
        if (dbgw.add_log && !message.empty())
            opts += " " + message;
        debugger_stop_command("break %s%s%s", where.c_str(), cond.c_str(), opts.c_str());
        break;
    }
    case 1: {
        if (where.empty()) {
            dbgw.message = "A watch needs a variable or an address.";
            return;
        }
        static const char *const access[] = {"write", "read", "access"};
        std::string cond = dbgw.add_cond == 1 ? " changes" : dbgw.add_cond == 2 ? " =" + value : "";
        debugger_stop_command("watch %s %s %s%s%s", where.c_str(), len.c_str(), access[dbgw.add_access], cond.c_str(),
                              opts.c_str());
        break;
    }
    case 2:
    case 3:
        if (first.empty() && !last.empty()) {
            dbgw.message = "Give the first block as well as the last.";
            return;
        }
        debugger_stop_command("on %s %s %s%s", dbgw.add_kind == 2 ? "sd-write" : "sd-read", first.c_str(), last.c_str(),
                              opts.c_str());
        break;
    case 4: {
        std::string to = where + (len.empty() ? "" : ":" + len);
        debugger_stop_command("on net-connect %s%s", to.c_str(), opts.c_str());
        break;
    }
    case 5:
        debugger_stop_command("on fault%s", opts.c_str());
        break;
    case 6:
        debugger_stop_command("on stack-overflow %s%s", where.c_str(), opts.c_str());
        break;
    case 7:
        debugger_stop_command("on null-pointer%s", opts.c_str());
        break;
    }
}

void debugger_add_form()
{
    float em = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(10 * em);
    if (ImGui::Combo("##kind", &dbgw.add_kind, stop_kinds, IM_ARRAYSIZE(stop_kinds))) {
        dbgw.add_where.clear();
        dbgw.add_len.clear();
    }
    switch (dbgw.add_kind) {
    case 0:
        ImGui::SameLine();
        ImGui::SetNextItemWidth(16 * em);
        ImGui::InputTextWithHint("##where", "address or function", &dbgw.add_where);
        tip("Such as main, main+0x10 or 10000234: a bare number is hex here");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(18 * em);
        if (dbgw.add_focus) {
            ImGui::SetKeyboardFocusHere();
            dbgw.add_focus = false;
        }
        ImGui::InputTextWithHint("##if", "condition (always)", &dbgw.add_if);
        tip("Halts or logs only when this is not 0, such as r2 > 512, counter == 5 or *(r0 + 4) != 0. As in C, "
            "a variable's name is its value and &name its address; numbers are decimal unless they start with "
            "0x, and comparisons are unsigned");
        break;
    case 1:
        ImGui::SameLine();
        ImGui::SetNextItemWidth(14 * em);
        ImGui::InputTextWithHint("##where", "variable or address", &dbgw.add_where);
        tip("A variable is watched over its whole size. Anything else, such as &buf[0], *ptr, sp or 20000818 (a "
            "bare number is hex here), is an address watched over 4 bytes unless a length is given");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(4 * em);
        ImGui::InputTextWithHint("##len", "bytes", &dbgw.add_len, ImGuiInputTextFlags_CharsDecimal);
        tip("How many bytes to watch");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(7 * em);
        ImGui::Combo("##access", &dbgw.add_access, "Write\0Read\0Read or write\0");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(8 * em);
        ImGui::Combo("##cond", &dbgw.add_cond, "Any value\0Value changes\0Value is\0");
        tip("Value changes ignores a write of the value already there; Value is waits for a write that leaves the "
            "watched bytes (up to 4) holding the value given");
        if (dbgw.add_cond == 2) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(6 * em);
            ImGui::InputTextWithHint("##value", "0x2a or 42", &dbgw.add_value);
        }
        break;
    case 2:
    case 3:
        ImGui::SameLine();
        ImGui::SetNextItemWidth(7 * em);
        ImGui::InputTextWithHint("##first", "first block", &dbgw.add_first, ImGuiInputTextFlags_CharsDecimal);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(7 * em);
        ImGui::InputTextWithHint("##last", "last block", &dbgw.add_last, ImGuiInputTextFlags_CharsDecimal);
        tip("Leave both empty for any block, or the last empty for the first block alone");
        break;
    case 4:
        ImGui::SameLine();
        ImGui::SetNextItemWidth(14 * em);
        ImGui::InputTextWithHint("##where", "host (any)", &dbgw.add_where);
        tip("An IP address, or a name the firmware looked up such as example.com, which also matches "
            "www.example.com");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(5 * em);
        ImGui::InputTextWithHint("##len", "port", &dbgw.add_len, ImGuiInputTextFlags_CharsDecimal);
        break;
    case 6:
        ImGui::SameLine();
        ImGui::SetNextItemWidth(18 * em);
        ImGui::InputTextWithHint("##where", "lowest address (from names)", &dbgw.add_where);
        tip("Halts or logs when a core's stack pointer goes below the lowest address of its stack. Leave this "
            "empty for the ends the firmware was linked with, __StackBottom and __StackOneBottom, which need its "
            "names; or give the lowest address the stack may use, such as 20081800, and choose its core");
        break;
    case 7:
        ImGui::SameLine();
        ImGui::TextDisabled("a read or write in the first 4 KB of memory");
        tip("Address 0 is the boot ROM, so reading through a null pointer goes unnoticed on the device. What the "
            "ROM's own code reads, and reads of the ROM's header at 10 to 1f that find its functions, are left out");
        break;
    }
    int action = dbgw.add_log;
    ImGui::SetNextItemWidth(5 * em);
    if (ImGui::Combo("##action", &action, "Halt\0Log\0"))
        dbgw.add_log = action == 1;
    tip("Halt stops the machine; Log adds a line to Events below and lets it run on");
    if (dbgw.add_kind == 0 && dbgw.add_log) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(20 * em);
        ImGui::InputTextWithHint("##message", "message (where it was)", &dbgw.add_message);
        tip("What to log, with values in braces: {r2} in decimal, {r2:x} in hex, {r2:d} signed, {r1:s} the string "
            "r1 points to and {r0:c} a character; any expression goes in the braces, such as {counter} or "
            "{*(sp + 4):x}");
    }
    if (dbgw.add_kind == 0 || dbgw.add_kind == 1 || dbgw.add_kind >= 5) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(8.5f * em);
        ImGui::Combo("##core", &dbgw.add_core, "Either core\0Core 0\0Core 1\0");
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(4 * em);
    ImGui::InputTextWithHint("##after", "after", &dbgw.add_after, ImGuiInputTextFlags_CharsDecimal);
    tip("How many hits to let go by before it halts or logs; each still counts");
    ImGui::SameLine();
    ImGui::Checkbox("Once", &dbgw.add_once);
    tip("Takes the stop away once it has halted or logged");
    ImGui::SameLine();
    if (ImGui::Button("Add"))
        debugger_add_stop();
    if (dbgw.add_kind == 2)
        note("Fires when a block reaches the card, which a file library may do well after the app's write, at a "
             "sync or close. A code breakpoint on the write function stops at the call itself.");
    else if (dbgw.add_kind == 4)
        note("Fires when the connection request leaves the WiFi chip, after the app's connect call. A code "
             "breakpoint on that call stops at the call itself.");
}

void debugger_breakpoints()
{
    float em = ImGui::GetFontSize();
    debugger_add_form();
    float avail = ImGui::GetContentRegionAvail().y;
    ImGui::BeginChild("stops", ImVec2(0, std::max(6 * em, avail * 0.45f)), ImGuiChildFlags_Borders);
    if (dbgw.stops.empty())
        note("No breakpoints or stops are set. Add one above, click beside an instruction in Code, or right-click a "
             "byte in Memory.");
    else if (ImGui::BeginTable("stops", 8, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("On");
        ImGui::TableSetupColumn("Kind");
        ImGui::TableSetupColumn("What", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("When", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Core");
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Hits");
        ImGui::TableSetupColumn("");
        ImGui::TableHeadersRow();
        static const char *const kinds[] = {"Breakpoint", "Watch", "SD write", "SD read",
                                            "Connect",    "Fault", "Stack",    "Null"};
        const picocalc_sim_dbg_stop_t *gone = nullptr, *toggled = nullptr;
        for (size_t i = 0; i < dbgw.stops.size(); i++) {
            const picocalc_sim_dbg_stop_t &s = dbgw.stops[i];
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool on = s.enabled;
            if (ImGui::Checkbox("##on", &on))
                toggled = &s;
            ImGui::TableNextColumn();
            ImGui::Selectable(kinds[s.kind], false,
                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap);
            if (ImGui::BeginPopupContextItem("stop")) {
                if (s.kind == PICOCALC_SIM_STOP_CODE && ImGui::MenuItem("Show in Code"))
                    debugger_show_code(s.addr);
                bool at_memory = s.kind == PICOCALC_SIM_STOP_WATCH || s.kind == PICOCALC_SIM_STOP_STACK;
                if (at_memory && ImGui::MenuItem("Show in Memory"))
                    debugger_show_memory(s.addr);
                if (ImGui::MenuItem(s.enabled ? "Disable" : "Enable"))
                    toggled = &s;
                if (ImGui::MenuItem("Remove"))
                    gone = &s;
                ImGui::EndPopup();
            }
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", s.what);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", s.when);
            ImGui::TableNextColumn();
            if (s.kind == PICOCALC_SIM_STOP_SD_WRITE || s.kind == PICOCALC_SIM_STOP_SD_READ ||
                s.kind == PICOCALC_SIM_STOP_NET_CONNECT)
                ImGui::TextUnformatted("");
            else if (s.core < 0)
                ImGui::TextUnformatted("Either");
            else
                ImGui::Text("%d", s.core);
            ImGui::TableNextColumn();
            if (s.log && s.message[0])
                ImGui::TextWrapped("Log \"%s\"", s.message);
            else
                ImGui::TextUnformatted(s.log ? "Log" : "Halt");
            ImGui::TableNextColumn();
            ImGui::Text("%u", s.hits);
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Remove"))
                gone = &s;
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (gone) {
            picocalc_sim_dbg_remove_stop(gone);
            dbgw.stale = true;
        }
        if (toggled) {
            char out[512];
            if (!picocalc_sim_dbg_enable_stop(toggled->id, !toggled->enabled, out, sizeof(out)))
                dbgw.message = out;
            dbgw.stale = true;
        }
    }
    ImGui::EndChild();

    ImGui::SeparatorText("Events");
    if (ImGui::SmallButton("Clear")) {
        picocalc_sim_dbg_clear_hits();
        dbgw.hits.clear();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy")) {
        std::string all;
        char line[256];
        for (auto &h : dbgw.hits) {
            snprintf(line, sizeof(line), "%llu.%06llu %s\n", (unsigned long long)(h.us / 1000000),
                     (unsigned long long)(h.us % 1000000), h.text);
            all += line;
        }
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SameLine();
    note("Every hit of a stop, with the time since power on, whether it halted or logged. Double-click one to "
         "see its code, or right-click it.");
    ImGui::BeginChild("events", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    bool at_end = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1;
    ImGuiListClipper clip;
    clip.Begin((int)dbgw.hits.size());
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
            const picocalc_sim_dbg_hit_t &h = dbgw.hits[(size_t)i];
            ImGui::PushID(i);
            char when[32];
            snprintf(when, sizeof(when), "%6llu.%06llu", (unsigned long long)(h.us / 1000000),
                     (unsigned long long)(h.us % 1000000));
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            bool open = ImGui::Selectable(when, false,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick |
                                              ImGuiSelectableFlags_AllowOverlap);
            ImGui::PopStyleColor();
            if (open && h.has_pc && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                debugger_show_code(h.pc);
            if (ImGui::BeginPopupContextItem("event")) {
                char label[48];
                if (h.has_pc) {
                    snprintf(label, sizeof(label), "Show code at %08x", h.pc);
                    if (ImGui::MenuItem(label))
                        debugger_show_code(h.pc);
                }
                if (h.has_addr) {
                    snprintf(label, sizeof(label), "Show memory at %08x", h.addr);
                    if (ImGui::MenuItem(label))
                        debugger_show_memory(h.addr);
                }
                if (ImGui::MenuItem("Copy"))
                    ImGui::SetClipboardText((std::string(when) + " " + h.text).c_str());
                ImGui::EndPopup();
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(h.text);
            ImGui::PopID();
        }
    // Stays at the newest event unless scrolled back to read an older one.
    if (at_end)
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

// Sets a data watch that halts, or logs, when an expression's value changes.
void debugger_watch_changes(const std::string &expr, bool log)
{
    char err[256];
    bool reg;
    uint32_t addr;
    int size;
    if (!picocalc_sim_dbg_place(dbgw.core, expr.c_str(), &reg, &addr, &size, err, sizeof(err))) {
        dbgw.message = err;
        return;
    }
    if (reg) {
        dbgw.message = "The machine cannot stop when a register changes, only when memory does.";
        return;
    }
    bool name = !expr.empty() && (isalpha((unsigned char)expr[0]) || expr[0] == '_') &&
                std::all_of(expr.begin(), expr.end(), [](char ch) { return isalnum((unsigned char)ch) || ch == '_'; });
    if (name)
        debugger_stop_command("watch %s write changes%s", expr.c_str(), log ? " log" : "");
    else
        debugger_stop_command("watch %08x %d write changes%s", addr, size, log ? " log" : "");
}

void debugger_watch()
{
    float em = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(22 * em);
    bool add = ImGui::InputTextWithHint("##add", "expression to watch", &dbgw.watch_add,
                                        ImGuiInputTextFlags_EnterReturnsTrue);
    tip("Such as counter, r0, *(sp + 8), byte(&flags) or buf_len * 2. As in C, a variable's name is its value and "
        "&name its address; numbers are decimal unless they start with 0x");
    if (add)
        ImGui::SetKeyboardFocusHere(-1);
    ImGui::SameLine();
    add |= ImGui::Button("Add");
    size_t a = dbgw.watch_add.find_first_not_of(" \t"), b = dbgw.watch_add.find_last_not_of(" \t");
    if (add && a != std::string::npos) {
        debugger_add_watch(dbgw.watch_add.substr(a, b - a + 1));
        dbgw.watch_add.clear();
    }
    if (dbgw.watches.empty()) {
        note("Nothing is watched. Add an expression above, or right-click a byte in Memory.");
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("Remove all")) {
        dbgw.watches.clear();
        return;
    }
    int gone = -1;
    if (ImGui::BeginTable("watches", 4, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Expression", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Show as");
        ImGui::TableSetupColumn("");
        ImGui::TableHeadersRow();
        uint64_t now = picocalc_sim_mono_ns();
        for (size_t i = 0; i < dbgw.watches.size(); i++) {
            auto &w = dbgw.watches[i];
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Selectable(w.expr.c_str(), false,
                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap |
                                  ImGuiSelectableFlags_AllowDoubleClick);
            bool edit = ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (ImGui::BeginPopupContextItem("watch")) {
                if (ImGui::MenuItem("Halt when it changes"))
                    debugger_watch_changes(w.expr, false);
                if (ImGui::MenuItem("Log when it changes"))
                    debugger_watch_changes(w.expr, true);
                if (ImGui::MenuItem("Graph", nullptr, &w.graph) && w.graph)
                    w.history.clear();
                char err[160];
                bool reg;
                uint32_t addr;
                int size;
                if (picocalc_sim_dbg_place(dbgw.core, w.expr.c_str(), &reg, &addr, &size, err, sizeof(err)) && !reg &&
                    ImGui::MenuItem("Show in Memory"))
                    debugger_show_memory(addr);
                if (ImGui::MenuItem("Copy value"))
                    ImGui::SetClipboardText(w.text.c_str());
                if (ImGui::MenuItem("Remove"))
                    gone = (int)i;
                ImGui::EndPopup();
            }
            ImGui::TableNextColumn();
            if (dbgw.edit_watch == (int)i) {
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (dbgw.edit_focus) {
                    ImGui::SetKeyboardFocusHere();
                    dbgw.edit_focus = false;
                }
                if (ImGui::InputText("##edit", &dbgw.edit_text, ImGuiInputTextFlags_EnterReturnsTrue)) {
                    char err[256];
                    if (!picocalc_sim_dbg_assign(dbgw.core, w.expr.c_str(), dbgw.edit_text.c_str(), err, sizeof(err)))
                        dbgw.message = err;
                    dbgw.edit_watch = -1;
                    dbgw.stale = true;
                } else if (ImGui::IsItemDeactivated()) {
                    dbgw.edit_watch = -1;
                }
            } else if (!w.ok) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.4f, 1.0f));
                ImGui::TextWrapped("%s", w.text.c_str());
                ImGui::PopStyleColor();
            } else {
                // What the last step or run changed, or while running what changed in the last second.
                bool changed = dbgw.st.halted ? !w.before.empty() && w.before != w.text
                                              : w.changed_ns && now - w.changed_ns < 1000000000ull;
                if (changed)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1.0f));
                ImGui::TextWrapped("%s", w.text.c_str());
                if (changed)
                    ImGui::PopStyleColor();
                edit |= ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            }
            if (edit) {
                char err[256];
                bool reg;
                uint32_t addr;
                int size;
                if (!picocalc_sim_dbg_place(dbgw.core, w.expr.c_str(), &reg, &addr, &size, err, sizeof(err))) {
                    dbgw.message = err;
                } else if (reg && !dbgw.st.halted) {
                    dbgw.message = "A register can be changed only while the machine is halted.";
                } else {
                    char value[32];
                    snprintf(value, sizeof(value), watch_format_chars[w.fmt] == 'x' ? "0x%x" : "%u", w.value);
                    dbgw.edit_text = value;
                    dbgw.edit_watch = (int)i;
                    dbgw.edit_focus = true;
                    dbgw.message.clear();
                }
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(ImGui::CalcTextSize("Decimal and hex").x + ImGui::GetFrameHeight() +
                                    2 * ImGui::GetStyle().FramePadding.x);
            ImGui::Combo("##fmt", &w.fmt, watch_formats, IM_ARRAYSIZE(watch_formats));
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Remove"))
                gone = (int)i;
            if (w.graph) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(1);
                if (w.history.size() < 2) {
                    ImGui::TextDisabled("The graph starts as the value is read.");
                } else {
                    auto [lo, hi] = std::minmax_element(w.history.begin(), w.history.end());
                    char range[64];
                    snprintf(range, sizeof(range), "%g to %g", (double)*lo, (double)*hi);
                    ImGui::PlotLines("##graph", w.history.data(), (int)w.history.size(), 0, range, FLT_MAX, FLT_MAX,
                                     ImVec2(-FLT_MIN, 4 * em));
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (gone >= 0) {
        dbgw.watches.erase(dbgw.watches.begin() + gone);
        dbgw.edit_watch = -1;
    }
    note("Values are read ten times a second as the core shown sees them, changes standing out. Double-click a "
         "value to change it; right-click a row to halt or log when it changes, or to graph it.");
}

void debugger_save_profile(const char *path, bool folded)
{
    char out[4096 + 64];
    if (picocalc_sim_dbg_command((std::string(folded ? "profile folded " : "profile write ") + path).c_str(), out,
                                 sizeof(out)))
        dbgw.message.clear();
    else
        dbgw.message = out;
}

void debugger_profile()
{
    float em = ImGui::GetFontSize();
    const picocalc_sim_dbg_profile_t &p = dbgw.prof;
    static const int every[] = {10, 100, 1000};
    static const char *const every_names[] = {"every 10 us", "every 100 us", "every 1 ms"};
    if (ImGui::Button(p.on ? "Stop" : "Start")) {
        if (p.on)
            debugger_stop_command("profile stop");
        else
            dbgw.prof_mine = debugger_stop_command("profile start%s every %d", dbgw.prof_calls ? " calls" : "",
                                                   every[dbgw.prof_every]);
        dbgw.prof_count = ~0ull;
    }
    tip("Records which instruction each core is running at moments spread over emulated time, until it is stopped. "
        "The machine runs just as it does without it, a little slower");
    ImGui::SameLine();
    ImGui::BeginDisabled(p.on);
    ImGui::Checkbox("With callers", &dbgw.prof_calls);
    tip("Records the calls that led to each instruction as well, so that a function's time can take in what it "
        "called. Starting with a different choice from the samples already taken clears them");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::CalcTextSize(every_names[1]).x + ImGui::GetFrameHeight() +
                            2 * ImGui::GetStyle().FramePadding.x);
    ImGui::Combo("##every", &dbgw.prof_every, every_names, IM_ARRAYSIZE(every_names));
    tip("The emulated time from one sample to the next, which varies a little around this so as not to keep step "
        "with the firmware's own timers");
    ImGui::EndDisabled();
    uint64_t all = debugger_samples(0) + debugger_samples(1), core_all = debugger_samples(dbgw.core);
    ImGui::SameLine();
    ImGui::BeginDisabled(!all);
    if (ImGui::Button("Clear")) {
        debugger_stop_command("profile clear");
        dbgw.prof_count = ~0ull;
    }
    ImGui::SameLine();
    if (ImGui::Button("Save..."))
        pick(PICK_PROFILE);
    tip("Writes every function's share for each core and the instructions with the most samples to a text file");
    ImGui::SameLine();
    ImGui::BeginDisabled(!p.calls);
    if (ImGui::Button("Save callers..."))
        pick(PICK_PROFILE_FOLDED);
    tip("Writes each run of calls that the samples found and how many found it to a text file, a line each with "
        "the functions joined by semicolons, as flame graph tools read them. Needs samples taken with callers");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(14 * em);
    ImGui::InputTextWithHint("##filter", "function name", &dbgw.prof_filter);

    // Making the rows holds the machine up for a moment, so they are read again at most once a second.
    uint64_t now = picocalc_sim_mono_ns();
    if (all != dbgw.prof_count && (dbgw.prof_count == ~0ull || now - dbgw.prof_ns > 1000000000ull)) {
        dbgw.prof_rows.resize(all ? 8192 : 0);
        if (all)
            dbgw.prof_rows.resize((size_t)picocalc_sim_dbg_profile_rows(dbgw.prof_rows.data(), 8192));
        dbgw.prof_count = all;
        dbgw.prof_ns = now;
    }
    if (!all) {
        note(p.on ? "No samples yet: the machine is not running."
                  : "Start records where each core is at moments spread over emulated time. The functions are then listed "
                    "here by their share of the time of the core shown, and Code shows each instruction's share.");
        return;
    }
    double seconds = (double)core_all * p.every_us / 1e6;
    if (!core_all) {
        ImGui::Text("Core %d: no samples.", dbgw.core);
    } else {
        std::string held;
        if (p.stopped[dbgw.core]) {
            char text[48];
            snprintf(text, sizeof(text), ", %.1f%% held stopped", 100.0 * (double)p.stopped[dbgw.core] / (double)core_all);
            held = text;
        }
        ImGui::Text("Core %d: %.3f s sampled%s: %.1f%% running code, %.1f%% asleep%s.", dbgw.core, seconds,
                    p.on ? " so far" : "", 100.0 * (double)p.ran[dbgw.core] / (double)core_all,
                    100.0 * (double)p.asleep[dbgw.core] / (double)core_all, held.c_str());
    }
    if (p.lost) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%llu samples not kept in full.", (unsigned long long)p.lost);
        tip("There was no room to record more places or callers. Clear the samples to start again");
    }

    int core = dbgw.core;
    std::vector<const picocalc_sim_dbg_profile_row_t *> rows;
    for (auto &r : dbgw.prof_rows)
        if ((r.self[core] || r.total[core]) &&
            (dbgw.prof_filter.empty() || strstr(r.name, dbgw.prof_filter.c_str())))
            rows.push_back(&r);
    enum { COL_SELF, COL_TOTAL, COL_TIME, COL_NAME };
    float below = ImGui::GetTextLineHeightWithSpacing() * 2.2f;
    if (ImGui::BeginTable(p.calls ? "profile with calls" : "profile", p.calls ? 4 : 3,
                          ImGuiTableFlags_Sortable | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersOuter,
                          ImVec2(0, std::max(6 * em, ImGui::GetContentRegionAvail().y - below)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGuiTableColumnFlags down = ImGuiTableColumnFlags_PreferSortDescending;
        ImGui::TableSetupColumn("In it", down | ImGuiTableColumnFlags_DefaultSort, 0, COL_SELF);
        if (p.calls)
            ImGui::TableSetupColumn("With calls", down, 0, COL_TOTAL);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_NoSort, 0, COL_TIME);
        ImGui::TableSetupColumn("Function", ImGuiTableColumnFlags_WidthStretch, 0, COL_NAME);
        ImGui::TableHeadersRow();
        if (ImGuiTableSortSpecs *specs = ImGui::TableGetSortSpecs(); specs && specs->SpecsCount) {
            int by = (int)specs->Specs[0].ColumnUserID;
            bool up = specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            std::stable_sort(rows.begin(), rows.end(), [&](auto *a, auto *b) {
                if (up)
                    std::swap(a, b);
                if (by == COL_NAME)
                    return a->named != b->named ? a->named : a->named ? strcmp(a->name, b->name) > 0 : a->addr > b->addr;
                return by == COL_TOTAL ? a->total[core] > b->total[core] : a->self[core] > b->self[core];
            });
        }
        ImGuiListClipper clipper;
        clipper.Begin((int)rows.size());
        while (clipper.Step())
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                const picocalc_sim_dbg_profile_row_t &r = *rows[(size_t)i];
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                if (ImGui::Selectable("##row", false, ImGuiSelectableFlags_SpanAllColumns))
                    debugger_show_code(r.hot);
                ImGui::SetItemTooltip("%08x, %u bytes. Click to show its instruction with the most samples, at %08x",
                                      r.addr, r.size, r.hot);
                ImGui::SameLine(0, 0);
                ImGui::Text("%6.2f%%", 100.0 * (double)r.self[core] / (double)core_all);
                if (p.calls) {
                    ImGui::TableNextColumn();
                    ImGui::Text("%6.2f%%", 100.0 * (double)r.total[core] / (double)core_all);
                }
                ImGui::TableNextColumn();
                ImGui::Text("%9.1f ms", (double)r.self[core] * p.every_us / 1e3);
                ImGui::TableNextColumn();
                if (r.named)
                    ImGui::TextUnformatted(r.name);
                else
                    ImGui::TextDisabled("%s", r.name);
                ImGui::PopID();
            }
        if (rows.empty() && core_all && !dbgw.prof_filter.empty()) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(p.calls ? 3 : 2);
            ImGui::TextDisabled("Nothing sampled on this core has \"%s\" in its name.", dbgw.prof_filter.c_str());
        }
        ImGui::EndTable();
    }
    note(p.calls ? "Shares of the time sampled on the core shown: found in the function itself, and in it or anything "
                   "it had called. A core that is asleep counts where it sleeps, and an interrupt handler's time is "
                   "not counted for what it interrupted."
                 : "Shares of the time sampled on the core shown. A core that is asleep counts where it sleeps. Code "
                   "with no names is listed by address, 256 bytes to a row.");
}

void debugger_save_history(const char *path, bool full)
{
    char out[4096 + 64];
    if (picocalc_sim_dbg_command((std::string(full ? "history full " : "history write ") + path).c_str(), out, sizeof(out)))
        dbgw.message.clear();
    else
        dbgw.message = out;
}

void debugger_history()
{
    // The instructions listed, and the most rows read for them with their notes and repeats.
    enum { LINES = 2000, ROWS = 4000 };
    float em = ImGui::GetFontSize();
    // Reading the history holds the machine up for a moment, so while it runs that is done once a second.
    uint64_t now = picocalc_sim_mono_ns();
    if (dbgw.hist_count == ~0ull || dbgw.hist_core != dbgw.core ||
        now - dbgw.hist_ns > (dbgw.st.halted ? 100000000ull : 1000000000ull)) {
        bool was = dbgw.hist.on;
        picocalc_sim_dbg_history(&dbgw.hist);
        dbgw.hist_ns = now;
        uint64_t kept = dbgw.hist.kept[dbgw.core];
        if (kept != dbgw.hist_count || dbgw.hist_core != dbgw.core || was != dbgw.hist.on) {
            dbgw.hist_rows.resize(kept ? ROWS : 0);
            if (kept)
                dbgw.hist_rows.resize((size_t)picocalc_sim_dbg_history_rows(dbgw.core, LINES, dbgw.hist_rows.data(), ROWS));
            dbgw.hist_count = kept;
            dbgw.hist_core = dbgw.core;
            dbgw.hist_bottom = true;
        }
    }
    const picocalc_sim_dbg_history_t &h = dbgw.hist;
    if (ImGui::Button(h.on ? "Stop" : "Start")) {
        if (h.on)
            debugger_stop_command("history off");
        else
            dbgw.hist_mine = debugger_stop_command("history on");
        dbgw.hist_count = ~0ull;
    }
    tip("Records every instruction each core runs until it is stopped, so that after a halt the instructions that "
        "led there can be read here. The machine runs as it does without it, but slower: about a third slower in a "
        "tight loop, and a little over half as fast in code that goes many ways, as an interpreter's does");
    ImGui::SameLine();
    ImGui::BeginDisabled(!h.kept[0] && !h.kept[1]);
    if (ImGui::Button("Clear")) {
        debugger_stop_command("history clear");
        dbgw.hist_count = ~0ull;
    }
    ImGui::SameLine();
    if (ImGui::Button("Save..."))
        pick(PICK_HISTORY);
    tip("Writes all that is kept for both cores to a text file, laid out as it is here");
    ImGui::SameLine();
    if (ImGui::Button("Save in full..."))
        pick(PICK_HISTORY_FULL);
    tip("Writes the last million instructions of each core to a text file one after another, with what repeated "
        "written out each time it ran, which is the form to compare two runs in");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (h.kept[dbgw.core])
        ImGui::Text("Core %d: %llu instructions kept%s.", dbgw.core, (unsigned long long)h.kept[dbgw.core],
                    h.on ? " so far" : "");
    else
        ImGui::TextDisabled(h.on ? "Core %d: nothing recorded yet." : "Core %d: nothing recorded.", dbgw.core);
    if (dbgw.hist_rows.empty()) {
        note(h.on ? "Recording. What the core shown runs is listed here once it has run something."
                  : "Start records every instruction each core runs. After a halt, the last ones the core shown ran are "
                    "listed here, the newest last, with exceptions marked where they were taken and a loop listed once "
                    "with how many times it ran.");
        return;
    }
    float line = ImGui::GetTextLineHeightWithSpacing();
    ImGui::BeginChild("history", ImVec2(0, -2.5f * line), ImGuiChildFlags_Borders);
    const ImVec4 amber(1.0f, 0.8f, 0.3f, 1.0f);
    float bar = 0.6f * em, addr_x = 4 * bar + 0.5f * em, text_x = addr_x + 6 * em, where_x = text_x + 22 * em;
    ImGuiListClipper clip;
    clip.Begin((int)dbgw.hist_rows.size());
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
            const picocalc_sim_dbg_history_row_t &r = dbgw.hist_rows[(size_t)i];
            bool count = r.kind == PICOCALC_SIM_HISTORY_REPEAT;
            int bars = std::min(r.depth, count ? 3 : 4);
            ImGui::PushID(i);
            // An empty item the full width of the row, which the row's texts are then drawn over.
            if (r.kind == PICOCALC_SIM_HISTORY_INSN) {
                ImGui::Selectable("##row", false, ImGuiSelectableFlags_AllowOverlap);
                if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))
                    debugger_show_code(r.addr);
            } else {
                ImGui::Dummy(ImVec2(1, ImGui::GetTextLineHeight()));
            }
            for (int b = 0; b < bars; b++) {
                ImGui::SameLine(b * bar + 0.25f * em, 0);
                ImGui::TextColored(amber, "|");
            }
            if (count) {
                ImGui::SameLine(bars * bar + 0.25f * em, 0);
                ImGui::TextColored(amber, "^");
                ImGui::SameLine(addr_x, 0);
                ImGui::TextColored(amber, "%s", r.text);
            } else if (r.kind == PICOCALC_SIM_HISTORY_NOTE) {
                ImGui::SameLine(addr_x, 0);
                ImGui::TextDisabled("%s", r.text);
            } else {
                ImGui::SameLine(addr_x, 0);
                ImGui::Text("%08x", r.addr);
                ImGui::SameLine(text_x, 0);
                ImGui::TextUnformatted(r.text);
                ImGui::SameLine(where_x, 0);
                ImGui::TextDisabled("%s", r.where);
            }
            ImGui::PopID();
        }
    if (dbgw.hist_bottom)
        ImGui::SetScrollHereY(1.0f);
    dbgw.hist_bottom = false;
    ImGui::EndChild();
    note("The last instructions the core shown ran, the newest last. A bar marks instructions that ran several times "
         "one after another, with how many times under it. Double-click an instruction to see it in Code.");
}

void debugger_contents()
{
    if (dbgw.stale || picocalc_sim_mono_ns() - dbgw.read_ns > 100000000ull)
        debugger_read();
    debugger_toolbar();
    if (debugger_pick(prompt_kind))
        path_popup();
    if (!dbgw.st.ready)
        return;
    if (ImGui::BeginTabBar("debugger")) {
        int select = dbgw.select_tab;
        dbgw.select_tab = -1;
        auto flags = [&](int tab) { return select == tab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None; };
        if (ImGui::BeginTabItem("Code", nullptr, flags(TAB_CODE))) {
            debugger_code();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Memory", nullptr, flags(TAB_MEMORY))) {
            debugger_memory();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Peripherals", nullptr, flags(TAB_PERIPHERALS))) {
            debugger_peripherals();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Breakpoints", nullptr, flags(TAB_BREAKPOINTS))) {
            debugger_breakpoints();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Watch", nullptr, flags(TAB_WATCH))) {
            debugger_watch();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Profile", nullptr, flags(TAB_PROFILE))) {
            debugger_profile();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("History", nullptr, flags(TAB_HISTORY))) {
            debugger_history();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

// A window that is closed can no longer resume a machine it halted.
void debugger_closed()
{
    picocalc_sim_dbg_detach();
    if (dbgw.prof_mine)
        debugger_stop_command("profile stop");
    dbgw.prof_mine = false;
    if (dbgw.hist_mine)
        debugger_stop_command("history off");
    dbgw.hist_mine = false;
    dbgw.hist_count = ~0ull;
    dbgw.before.clear();
    dbgw.setup_restore = true;
    dbgw.setup_note.clear();
    dbgw.stale = true;
}


// The windows of picocalc-sim's own beside the PicoCalc's: OS windows, each with a Dear ImGui context
// of its own, so that each is as big as it needs to be whatever the LCD's scale, and their tooltips
// are not cut off at the edge of the PicoCalc's window.
struct tool_window {
    const char *title;
    bool *shown;
    void (*contents)();
    // Points wide and high, and whether the window fits its contents each frame rather than
    // taking the size it is given.
    float width, height;
    bool fits;
    void (*closed)() = nullptr;
    SDL_Window *win = nullptr;
    SDL_Renderer *ren = nullptr;
    ImGuiContext *ctx = nullptr;
    // Frames laid out while hidden, so that it is first shown at the size its contents need.
    int frames = 0;
};

tool_window tools[] = {
    {"Settings", &show_settings, settings_contents, 520, 240, true},
    {"Log", &show_log, log_contents, 560, 240, false},
    {"Keyboard", &show_keys, keys_contents, 480, 240, true},
    {"About picocalc-sim", &show_about, about_contents, 420, 240, true},
    {"SD card files", &show_files, files_contents, 640, 460, false, files_closed},
    {"Debugger", &show_debugger, debugger_contents, 980, 640, false, debugger_closed},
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
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, (Sint64)(t.height * content_scale));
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
        else if (!*t.shown && t.win) {
            close_tool(t);
            if (t.closed)
                t.closed();
        }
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
    for (auto &t : tools)
        if (t.win && ((t.shown == &show_settings && settings_pick(kind)) || (t.shown == &show_files && files_pick(kind)) ||
                      (t.shown == &show_debugger && debugger_pick(kind))))
            return t.win;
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
        if (t.win) {
            close_tool(t);
            if (t.closed)
                t.closed();
        }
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
        if (path && e->user.code == PICK_FILES_ADD) {
            std::vector<std::string> all;
            for (const char *p = path; *p; p += strlen(p) + 1)
                all.push_back(p);
            files_add(all);
            SDL_free(path);
        } else if (path) {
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
        if (t->shown == &show_files && files_drop(e))
            return true;
        // Something dropped on the other windows goes to the PicoCalc, as if dropped on its own.
        if (e->type == SDL_EVENT_DROP_FILE)
            return false;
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
    if (dialog_parent(prompt_kind) == window)
        path_popup();
    ImGui::Render();
    return menu_height * SDL_GetWindowPixelDensity(window);
}

void ui_render(void)
{
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
}
