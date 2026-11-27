// SPDX-License-Identifier: MIT
// Spectator/Broadcast Mode (id kizi.spectator-hud): watch the whole grid with the game's own spectator director, keep the
// race running after your crash, park your car and your teammate in the garage. The Swofty 1.6 calls do the work
// (spectator::set_active, follow, the pit lane binding), plus a few small patches of the game's code made while you spectate.
// The idea of keeping the car after terminal damage comes from Terminal Damage by nyannoying
// (https://github.com/nyannoying1337/f1-25-terminal-damage); the code here is our own.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <string_view>
#include <mutex>
#include <vector>

#include <swofty/events.hpp>
#include <swofty/hud.hpp>
#include <swofty/mixin.hpp>
#include <swofty/systems/sessions.hpp>
#include <swofty/systems/spectator.hpp>
#include <swofty/telemetry.hpp>
#include <swofty/overlay.hpp>
#include <swofty/overlay_ui.hpp>
#include <deque>

#include "tv_director.hpp"
// KIZI_PARK = 1 only in the private PPS build: park the extra F1 World entry at the safety car's spot (it needs the car tables of
// kizi_cars.hpp). The public addon is built with 0 and has none of that code.
#ifndef KIZI_PARK
#define KIZI_PARK 0
#endif
#include "kizi_cars.hpp"   // controller flag names (CUTSCENE) in every build; the car tables are only used with KIZI_PARK

namespace swofty::game {
// race control (launcher 1.10): the safety car / VSC conditions' updates (wrapped at the end of this file) and the red flag deploy
using Sess_ScCond_HazardDetected_Update_t = void(void *);
inline constexpr fn<"Sess_ScCond_HazardDetected_Update", Sess_ScCond_HazardDetected_Update_t> Sess_ScCond_HazardDetected_Update{};
using Sess_ScCond_TriggerVsc_Update_t = void(void *);
inline constexpr fn<"Sess_ScCond_TriggerVsc_Update", Sess_ScCond_TriggerVsc_Update_t> Sess_ScCond_TriggerVsc_Update{};
using Sess_RedFlagSystem_Deploy_t = void(void *, bool);
inline constexpr fn<"Sess_RedFlagSystem_Deploy", Sess_RedFlagSystem_Deploy_t> Sess_RedFlagSystem_Deploy{};
using Game_Pitlane_SetVehicleStatus_t = uint64_t(void *, uint64_t, uint64_t);
inline constexpr fn<"Game_Pitlane_SetVehicleStatus", Game_Pitlane_SetVehicleStatus_t> Game_Pitlane_SetVehicleStatus{};
using Sess_SpectatorHud_Hide_t = void();
inline constexpr fn<"Sess_SpectatorHud_Hide", Sess_SpectatorHud_Hide_t> Sess_SpectatorHud_Hide{};
#if KIZI_PARK
using Game_Place_Vehicle_t = void(void *car, const char *tag, int priority, const float *mtx_a, const float *mtx_b, float dt, uint32_t flags);
inline constexpr fn<"Game_Place_Vehicle", Game_Place_Vehicle_t> Game_Place_Vehicle{};
#endif
using Ne_Post_BusMessage_t = uint64_t(void *, void *);
inline constexpr fn<"Ne_Post_BusMessage", Ne_Post_BusMessage_t> Ne_Post_BusMessage{};
}

#define ADDON_STR2(x) #x
#define ADDON_STR(x) ADDON_STR2(x)
#ifdef ADDON_VERSION_RAW
#define ADDON_VERSION ADDON_STR(ADDON_VERSION_RAW)
#else
#define ADDON_VERSION "?"
#endif
#define TAG "spectator"

SWOFTY_SETTING(bool, auto_on, true);
SWOFTY_SETTING(std::string_view, tv_director, "off");
SWOFTY_SETTING(std::string_view, hotkey, "F4");
SWOFTY_SETTING(bool, leave_own_car, true);
SWOFTY_SETTING(std::string_view, camera_key, "C");
SWOFTY_SETTING(bool, keep_race, true);
SWOFTY_SETTING(std::string_view, garage_after, "6");
SWOFTY_SETTING(std::string_view, crash_watch, "now");
SWOFTY_SETTING(bool, crash_screen, false);   // test: the game's own crash screen first (flashback there); a Retire there is still kept from ending the race   // after a crash: now, 10 / 20 (seconds: time for a flashback first), key (only your spectate key)
SWOFTY_SETTING(bool, start_garage, false);
SWOFTY_SETTING(bool, park_teammate, true);
#if KIZI_PARK
SWOFTY_SETTING(std::string_view, park_where, "garage");
SWOFTY_SETTING(std::string_view, park_behind, "15");
SWOFTY_SETTING(bool, park_control, false);
#endif
SWOFTY_SETTING(bool, bg_run, true);
SWOFTY_SETTING(std::string_view, spect_hud, "auto");   // the game's spectator HUD while watching: auto (hidden with F1 Broadcast Overlay), show, hide
SWOFTY_SETTING(std::string_view, panel_mode, "off");   // off, on, on_open
SWOFTY_SETTING(std::string_view, panel_port, "8765");
SWOFTY_SETTING(std::string_view, island, "on");   // off, on (only while spectating; a saved "on" from before 0.2.7 keeps working), always (every race), reduced (every race, no animation)
SWOFTY_SETTING(std::string_view, island_key, "F");   // opens / closes the island menu with the cursor
SWOFTY_SETTING(std::string_view, island_style, "auto");   // full (the bar at the top), minimal (news cards at the bottom left), auto
SWOFTY_SETTING(std::string_view, island_close, "5");   // closing-in news: off, 5 (top 5), 10 (top 10)
SWOFTY_SETTING(std::string_view, news_key, "H");     // watch the car of the news the island shows
SWOFTY_SETTING(std::string_view, udp_port, "20777");
SWOFTY_SETTING(std::string_view, udp_forward, "off");
SWOFTY_SETTING(bool, debug_log, true);
SWOFTY_SETTING(std::string_view, retired_stay, "20");   // a retired AI car stays where it stopped this many seconds before the game moves it to its garage (off, 10, 20, 30)
SWOFTY_SETTING(bool, fb_parked, false);  // test: the instant replay (watch only, no flashback) while your car is parked in its garage

// 0.2.6: the game's own overtake (OVTK) and collision (COLL) events seen on UDP, for AI Driver Behaviour's race stats
// (it reads them through kizi_udp_counts: the game sends its telemetry to one port only, and this addon holds it).
#include <atomic>
static std::atomic<int> g_udp_ovtk{0}, g_udp_coll{0}, g_udp_rtmt{0};
extern "C" __declspec(dllexport) void kizi_udp_counts(int *ovtk, int *coll)
{
    if (ovtk)
        *ovtk = g_udp_ovtk.load();
    if (coll)
        *coll = g_udp_coll.load();
}
// 0.2.7: retirements (RTMT) too
extern "C" __declspec(dllexport) void kizi_udp_counts3(int *ovtk, int *coll, int *rtmt)
{
    kizi_udp_counts(ovtk, coll);
    if (rtmt)
        *rtmt = g_udp_rtmt.load();
}

namespace {

#define LOG(...) swofty::log("[" TAG "] " __VA_ARGS__)

double now()
{
    return double(GetTickCount64()) / 1000.0;
}

// the web panel (broadcast_panel.hpp) is switched on in the settings
bool panel_on()
{
    std::string_view m = panel_mode;
    return m == "on" || m == "on_open";
}

double g_spec_t0 = 0;   // when the director was switched on (0 = off): log times are "+seconds" since then

std::string tstamp()
{
    char b[24];
    if (g_spec_t0 > 0)
        snprintf(b, sizeof b, "+%.2fs", now() - g_spec_t0);
    else
        snprintf(b, sizeof b, "off");
    return b;
}

// Names of the HUD hide reason bits, from the exe (who sets them).
const char *hm_name(int b)
{
    switch (b) {
    case 0: return "spectating-state(0)";
    case 1: return "pause(1)";
    case 4: return "pre-race(4)";
    case 5: return "doughnut(5)";
    case 6: return "spectator-hud-hide(6)";
    case 8: return "ai-pit-state(8)";
    case 9: return "safety-car-tether(9)";
    case 10: return "controller-flag(10)";
    default: return nullptr;
    }
}

std::string hm_text(uint32_t m)
{
    if (!m)
        return "none";
    std::string r;
    for (int b = 0; b < 16; b++)
        if (m >> b & 1) {
            if (!r.empty())
                r += ",";
            r += hm_name(b) ? hm_name(b) : ("reason" + std::to_string(b)).c_str();
        }
    return r;
}

bool game_in_front()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

int key_vk(std::string_view k)
{
    if (k.size() == 1 && ((k[0] >= 'A' && k[0] <= 'Z') || (k[0] >= '0' && k[0] <= '9')))
        return k[0];   // a letter or a digit: its virtual key code is the character
    if (k.size() >= 2 && k[0] == 'F') {
        int n = std::atoi(std::string(k.substr(1)).c_str());
        if (n >= 1 && n <= 12)
            return VK_F1 + n - 1;
    }
    return 0;   // "none"
}

std::atomic<int> g_player{-1};   // your vehicle index, learnt from the session events

std::atomic<bool> kc_broken{false};  // the terminal damage message was dropped for your car
double kc_since = 0;                 // when watching started after the crash (the wreck's garage timer counts from it)
// After a crash: 0 = waiting (a few seconds for a flashback, or for your spectate key), 1 = watching may start and the wreck may go to
// the garage, 2 = you switched watching off after the crash (only your key starts it again; a flashback still undoes the crash)
std::atomic<int> kc_watch{1};
std::atomic<double> kc_crash_t{0};      // when the crash message was dropped
std::atomic<double> g_flashback_t{0};   // the game's UDP feed reported a flashback (event FLBK) at this time
std::atomic<bool> g_watching{false};    // spectating is on (a copy of `active` for the UDP thread)
std::atomic<uint32_t> kc_parked{0};  // bit mask of the cars parked in the garage on purpose: they stay there
std::atomic<bool> kc_garaged{false}; // your wreck was sent to the garage: it stays there
std::atomic<int> kc_vehicle{-1};     // your car, when the message for it was dropped
std::atomic<int> kc_release_car{-1}; // a restart came while we held this car in its garage: it is given back (status 1) on the next tick
// 0.2.27: a retired AI car. When it retired (its controller flags or the RTMT event, whichever came first; 0 = not retired), whether the
// game's garage call went through, and that call held back for a while (retired_stay) so the car stays where it stopped.
std::atomic<double> g_ret_t[32];
std::atomic<uint32_t> g_ret_garaged{0};
struct RetHold {
    void *sys = nullptr;
    double due = 0;
};
RetHold g_ret_hold[32];
std::mutex g_ret_mu;
void ret_clear()
{
    for (auto &x : g_ret_t)
        x = 0;
    g_ret_garaged = 0;
    std::lock_guard<std::mutex> g(g_ret_mu);
    for (auto &h : g_ret_hold)
        h = {};
}
void ret_note(int car, const char *how);
// The entrants the game reports with its session events: car index, team id, human flag. Used to find your car and your
// teammate before the race (the telemetry feed is not available on every setup).
struct EntrantInfo {
    int car = -1;
    std::string team;
    bool human = false;
};
std::vector<EntrantInfo> g_entrants;
std::mutex g_entrants_mu;

double sess_t0 = 0;                  // session.start time (your car is looked for a few seconds later)
double next_learn = 0;
double sg_t0 = 0;                    // race.start seen at this time: the start-in-garage countdown (0 = off / done)
int sg_tries_log = 0;
std::atomic<bool> sg_parked{false};   // start-in-garage: your car was parked (maybe before the race started)
std::atomic<bool> sg_race{false};     // race.start was seen in this session
std::atomic<bool> g_reset_new_session{false};   // the reset came from session.start (a restart keeps your off choice)
double g_late_cleanup[3] = {0, 0, 0};   // after a restart the game rebuilds its HUD a little later: clean up again then
std::atomic<bool> g_reset_req{false};   // race.start / session.start seen: reset everything on the next tick
std::atomic<bool> g_no_session{false};  // the session ended: nothing switches spectating on until the next session / race start

// The session type from the session events (practice 0, qualifying 1, race 2, sprint 3, time trial 4; -1 = not known). The rule "move off a
// car that is out" only makes sense in a race: in practice and qualifying most cars sit in the pit lane or garage on purpose.
std::atomic<int> g_session_type{-1};

void note_player(const swofty::events::Context &ctx, const char *event)
{
    if (const auto &s = ctx.session()) {
        int t = int(s->type);
        if (g_session_type.exchange(t) != t)
            LOG("session type %d (%s), learnt at %s", t, t == 0 ? "practice" : t == 1 ? "qualifying" : t == 2 ? "race" : t == 3 ? "sprint" : "other", event);
    }
    const auto &p = ctx.player();
    if (!p)
        return;
    int car = int(p->car);
    if (g_player.exchange(car) != car)
        LOG("your car is vehicle %d (learnt at %s)", car, event);
}

void spectate_off(const char *why, bool race_end = false);

void clear_player(const char *event)
{
    // switch the director off before the session is torn down (the game crashed on exit with it still on)
    spectate_off(event);
    g_no_session = true;   // a leftover (the key's on state, a pending refresh) switched it on again while the session was torn down
    if (g_player.exchange(-1) != -1)
        LOG("%s: session over, your car forgotten", event);
}

void watch_player_events()
{
    for (const char *pt : {"session.start", "race.start", "session.state.enter", "session.grid", "session.formation_lap"}) {
        std::string name = pt;
        auto r = swofty::events::on(pt).after([name](std::span<const std::byte> pl, const swofty::events::Context &ctx) {
            if (debug_log)
                LOG("%s GAME EVENT %s (payload %zu bytes)", tstamp().c_str(), name.c_str(), pl.size());
            // a restart or a new session fires race.start / session.start again: start from a clean state
            if (name == "race.start" || name == "session.start") {
                g_reset_req = true;
                g_no_session = false;
                if (name == "session.start")
                    g_reset_new_session = true;
                if (name == "session.start") {
                    g_player = -1;
                    sess_t0 = now();
                    // a new session: the start-in-garage countdown begins now, so the car can be parked while the pre-race
                    // menus (setup, strategy) are still up
                    sg_parked = false;
                    sg_race = false;
                    sg_t0 = now();
                } else {
                    sg_race = true;
                }
                if (start_garage && name == "race.start") {
                    // The game builds the grid after the pre-race menus and puts every car on it, also one parked earlier (log of a
                    // pre-race parked car that stayed on the grid). So the car is parked again 2 s after the start, the same path that
                    // already works when it could not be parked before the race, and spectating starts then.
                    sg_parked = false;
                    sg_t0 = now();
                    LOG("%s START IN GARAGE: race.start: your car is parked (again) in 2 s", tstamp().c_str());
                } else if (name == "race.start" && !sg_parked.load()) {
                    sg_t0 = now();   // not parked yet (or the option was off before): try again now
                }
                // A wreck we held in its garage: the game's own "back to status 1" calls were blocked by the wrap, so at the restart the car
                // was still in its garage and the game gave it to the AI ("player car -1" at lights out, 5 of 5 restarts in a player's
                // log 2026-11-26). Not with Garage start: that parks the car again anyway.
                if (name == "race.start" && !start_garage) {
                    int held = kc_garaged.load() ? kc_vehicle.load() : -1;
                    if (held < 0 && g_player.load() >= 0 && (kc_parked.load() >> g_player.load() & 1))
                        held = g_player.load();
                    if (held >= 0)
                        kc_release_car = held;
                }
                kc_broken = false;    // at once, before the tick can send the car to the garage again
                kc_since = 0;
                kc_garaged = false;
                kc_parked = 0;   // at once: the game puts the car back on the grid now, the wrap must not hold it
                ret_clear();     // and no retired car's garage call is held any more
            }
            // the entrants list (car, team, human) comes with the session events once the grid is known
            auto parts = ctx.participants();
            if (!parts.empty()) {
                std::vector<EntrantInfo> list;
                for (const auto &e : parts)
                    list.push_back({int(e.car), std::string(e.team.id()), e.human});
                int humans = 0;
                for (const auto &e : list)
                    humans += e.human ? 1 : 0;
                {
                    std::lock_guard<std::mutex> g(g_entrants_mu);
                    g_entrants = std::move(list);
                }
                LOG("%s ENTRANTS from %s: %zu car(s), %d human", tstamp().c_str(), name.c_str(), parts.size(), humans);
            }
            note_player(ctx, name.c_str());
        });
        if (r != swofty::events::Result::ok)
            LOG("event %s: %s", pt, swofty::events::name(r));
    }
    for (const char *pt : {"session.end", "session.unload"}) {
        std::string name = pt;
        auto r = swofty::events::on(pt).after([name](std::span<const std::byte>, const swofty::events::Context &) {
            clear_player(name.c_str());
        });
        if (r != swofty::events::Result::ok)
            LOG("event %s: %s", pt, swofty::events::name(r));
    }
}

bool manual_on = false;          // switched on with the key
bool user_off = false;           // the key switched spectating off: nothing starts it again until the next race start
bool race_over = false;          // the race ended (podium/cutscene): no spectating until the next race start
double cam_kick_at = 0;           // when to press the game's camera key once after spectating went off
double after_off_log = 0;         // when to log the HUD masks after a switch-off
// The yellow SAFETY CAR banner of the game's spectator HUD stayed up after the safety car came in (switching spectating off and on
// cleared it). So when the safety car is gone, spectating is switched off and on once, and the car that was watched is followed again.
bool sc_seen = false;
double sc_next = 0, sc_bounce_at = 0, bounce_follow_at = 0;
int bounce_follow = -1;
double neg_first = 0, pos_since = 0;   // first time the director had no target in this stretch; since when it follows a car again
double lost_since = 0;           // the director has followed nobody since then (0 = it follows a car)
bool active = false;             // the director is on (we switched it on)
std::atomic<bool> hud_keep{false};   // keep the spectator HUD up (read by the hud.spectator.visible handler)
double act_started = 0, next_try = 0, last_log = 0, next_follow = 0;
int tries = 0, last_following = -2;
bool key_was_down = false;
HANDLE ai_event = nullptr;

// ---- the game's UDP telemetry: who is on which team (participants packet) ----------------------------------------------
// Settings > Telemetry: UDP on, IP 127.0.0.1, the port below, format 2026. Only the participants packet (id 4) is read: per
// car a flag "AI controlled", the team id (byte 3, or byte 5 on custom grids) and the name. That gives your car (the human
// one) and your teammate (same team) even before the race. If another program (another telemetry tool) already listens on
// the port, change the port of one of them.
std::atomic<int> udp_packets{0};

// The TV director (tv_director.hpp) reads the lap, session, car telemetry and event packets of the same port while the option is on.
tvd::Director g_tvd;

// The camera director's mode: the setting, or what the island's menu chose for this session (-1 = the setting).
std::atomic<int> g_dir_override{-1};

std::string_view dir_mode()
{
    static const std::string_view names[4] = {"off", "broadcast", "top10", "action"};
    int o = g_dir_override.load();
    return o >= 0 && o < 4 ? names[o] : std::string_view(tv_director);
}

bool tvd_enabled()
{
    std::string_view m = dir_mode();
    return m == "broadcast" || m == "top10" || m == "action";
}

std::atomic<int> g_dir_paused{-1};          // the camera director for the web panel: -1 off, 0 on, N = paused for N more seconds after a manual change
std::atomic<bool> g_tvd_resume{false};      // the panel's Resume button
std::atomic<int> g_view_car{-1}, g_view_cam{0};   // what the spectator camera shows (set by the tick, read by the web panel)
std::atomic<int> g_udp_state{0};   // 0 not listening, 1 listening, 2 port busy (for the web panel's message)
std::atomic<bool> g_live_on{false};        // live_feed.hpp: Swofty's live state delivers, the UDP socket stays closed
void bp_packet(const uint8_t *d, int n);   // broadcast_panel.hpp
bool island_on();                          // island.hpp
bool island_needs_udp();                   // island.hpp

// One packet of the game's UDP telemetry (from the socket, or built by the live feed from Swofty's live state): the counts for AI
// Driver Behaviour, the web panel / island data, the camera director and the entrants list.
void udp_handle(uint8_t *buf, int n)
{
    static std::string last_sig;
    uint16_t fmt = uint16_t(buf[0] | buf[1] << 8);
    if ((fmt == 2026 || fmt == 2025) && n >= 33 && buf[6] == 3) {   // 0.2.6: counts for AI Driver Behaviour's race stats
        if (!std::memcmp(buf + 29, "OVTK", 4))
            g_udp_ovtk++;
        else if (!std::memcmp(buf + 29, "COLL", 4))
            g_udp_coll++;
        else if (!std::memcmp(buf + 29, "RTMT", 4)) {
            g_udp_rtmt++;
            if (n >= 34)
                ret_note(buf[33], "RTMT event");
        }
        else if (!std::memcmp(buf + 29, "FLBK", 4))
            g_flashback_t = now();   // a flashback: undoes a crash that is still waiting (crash_watch)
    }
    if ((fmt == 2026 || fmt == 2025) && n >= 30 && (panel_on() || island_on()))
        bp_packet(buf, n);
    if (fmt == 2026 && n >= 30 && tvd_enabled()) {
        // the TV director: session (1), lap data (2), events (3) and car telemetry (6)
        double tn = now();
        switch (buf[6]) {
        case 1: g_tvd.feed_session(buf, n, tn); break;
        case 2: g_tvd.feed_lap(buf, n, tn); break;
        case 3: g_tvd.feed_event(buf, n, tn); break;
        case 6: g_tvd.feed_telemetry(buf, n, tn); break;
        default: break;
        }
    }
    if (fmt != 2026 || n < 30 || buf[6] != 4)
        return;
    int num = std::min<int>(buf[29], 24);
    if (n < 30 + num * 60)
        return;
    std::vector<EntrantInfo> list;
    std::string sig;
    for (int i = 0; i < num; i++) {
        const uint8_t *e = buf + 30 + i * 60;
        EntrantInfo en;
        en.car = i;
        en.human = e[0] == 0;
        en.team = std::to_string(e[3] != 255 ? e[3] : e[5]);
        list.push_back(en);
        sig += en.human ? 'H' : 'a';
        sig += en.team;
        sig += ',';
    }
    if (sig == last_sig)
        return;
    last_sig = sig;
    int humans = 0, me = -1;
    for (const auto &e : list)
        if (e.human) {
            humans++;
            if (me < 0)
                me = e.car;
        }
    {
        std::lock_guard<std::mutex> g(g_entrants_mu);
        g_entrants = std::move(list);
    }
    LOG("ENTRANTS from the UDP participants packet: %d car(s), %d human, first human car %d", num, humans, me);
}

DWORD WINAPI udp_main(void *)
{
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0)
        return 0;
    SOCKET us = INVALID_SOCKET;
    int bound_port = 0;
    uint8_t buf[2048];
    bool idle_logged = false;
    for (;;) {
        // the port is only opened when the data is needed: "park me" and "park my teammate" both on, or the TV director on.
        // Otherwise no socket at all, so another program (or another addon) can have the port.
        bool need = (start_garage && park_teammate) || tvd_enabled() || panel_on() || island_needs_udp();
        bool live = g_live_on.load();   // Swofty's live state delivers (live_feed.hpp): no socket
        if (!need || live) {
            if (live)
                g_udp_state = 1;   // data is there (the web panel's message)
            else
                g_udp_state = 0;
            if (us != INVALID_SOCKET) {
                closesocket(us);
                us = INVALID_SOCKET;
                bound_port = 0;
                LOG("UDP telemetry: port closed (%s)", live ? "Swofty's live state delivers the data" : "nothing needs it now");
            } else if (!idle_logged) {
                idle_logged = true;
                LOG("UDP telemetry: not listening (used for 'park my teammate too', the camera director, the web panel and the island while it shows)");
            }
            Sleep(1000);
            continue;
        }
        idle_logged = false;
        int port = std::atoi(std::string(std::string_view(udp_port)).c_str());
        if (us != INVALID_SOCKET && port != bound_port) {
            closesocket(us);
            us = INVALID_SOCKET;
        }
        if (us == INVALID_SOCKET) {
            us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (us != INVALID_SOCKET) {
                // no SO_REUSEADDR: on Windows it lets a second socket bind a port that is in use and take its packets, so another
                // telemetry tool (SimHub...) on the same port lost its data without a word. Without it a busy port is reported.
                DWORD to = 500;
                setsockopt(us, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&to), sizeof to);
                sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(uint16_t(port));
                a.sin_addr.s_addr = htonl(INADDR_ANY);
                if (bind(us, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0) {
                    g_udp_state = 2;
                    LOG("UDP telemetry: port %d is busy (another program uses it): team data not available, change the port in the settings", port);
                    closesocket(us);
                    us = INVALID_SOCKET;
                    Sleep(10000);
                    continue;
                }
                bound_port = port;
                g_udp_state = 1;
                LOG("UDP telemetry: listening on port %d (for:%s%s%s%s)", port, start_garage && park_teammate ? " teams" : "", tvd_enabled() ? " camera director" : "",
                    panel_on() ? " web panel" : "", island_needs_udp() ? " island" : "");
            } else {
                Sleep(5000);
                continue;
            }
        }
        int n = recv(us, reinterpret_cast<char *>(buf), sizeof buf, 0);
        if (n <= 0)
            continue;
        udp_packets++;
        // pass every packet on to another program (SimHub or similar) that listens on its own port: the game sends its
        // telemetry to one port only
        {
            std::string_view fw = udp_forward;
            int fport = fw == "off" ? 0 : std::atoi(std::string(fw).c_str());
            if (fport > 0 && fport != bound_port) {
                static SOCKET fs = INVALID_SOCKET;
                if (fs == INVALID_SOCKET)
                    fs = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_port = htons(uint16_t(fport));
                to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                sendto(fs, reinterpret_cast<const char *>(buf), n, 0, reinterpret_cast<sockaddr *>(&to), sizeof to);
                static bool said = false;
                if (!said) {
                    said = true;
                    LOG("UDP telemetry: every packet is also passed on to 127.0.0.1:%d", fport);
                }
            }
        }
        udp_handle(buf, n);
    }
}
#include "live_feed.hpp"

// ---- keep the game running when its window loses focus (ported from AI Drive) ----------------------------------------
// Keeps the game running when its window loses focus (you click the web panel in a browser on the same PC).
// Included by ai_drive.cpp inside its anonymous namespace.
//
// The game's window procedure turns WM_ACTIVATEAPP into NeApplication2::onFocusChanged, which sends
// MessageGameWindowFocusLost and suspends the game (it pauses, and the audio engine is suspended). A filter in front of
// that procedure swallows the "you lost focus" messages while the web panel is on, so the game never learns it was
// deactivated. Gaining focus passes through as usual. The filter only drops messages; it changes nothing else.

std::atomic<bool> keep_running_now{false};   // the filter is active (web panel on and the option on)
std::atomic<int> keep_swallowed{0};
HWND keep_hwnd = nullptr;
WNDPROC keep_orig = nullptr;
bool keep_unicode = true;

// The window messages that can tell the game it lost focus, for the log (the first 80 only).
const char *keep_msg_name(UINT m)
{
    switch (m) {
    case WM_ACTIVATEAPP: return "ACTIVATEAPP";
    case WM_ACTIVATE: return "ACTIVATE";
    case WM_NCACTIVATE: return "NCACTIVATE";
    case WM_KILLFOCUS: return "KILLFOCUS";
    case WM_SETFOCUS: return "SETFOCUS";
    case WM_SIZE: return "SIZE";
    case WM_SHOWWINDOW: return "SHOWWINDOW";
    case WM_SYSCOMMAND: return "SYSCOMMAND";
    case WM_ENTERSIZEMOVE: return "ENTERSIZEMOVE";
    case WM_DISPLAYCHANGE: return "DISPLAYCHANGE";
    default: return nullptr;
    }
}

std::atomic<int> keep_traced{0};

LRESULT CALLBACK keep_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    bool drop = keep_running_now && ((m == WM_ACTIVATEAPP && !w) || (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE) ||
                                     m == WM_KILLFOCUS);
    if (const char *nm = keep_msg_name(m))
        if (keep_traced++ < 80)
            LOG("window message %s w=0x%llx l=0x%llx%s", nm, (unsigned long long)w, (unsigned long long)l,
                drop ? " - dropped, the game is not told" : keep_running_now ? "" : " (filter off)");
    if (drop) {
        keep_swallowed++;
        return 0;
    }
    return keep_unicode ? CallWindowProcW(keep_orig, h, m, w, l) : CallWindowProcA(keep_orig, h, m, w, l);
}

// The game's main window: the biggest visible top-level window of this process.
HWND keep_find_window()
{
    struct Best {
        HWND h = nullptr;
        long area = 0;
    } best;
    EnumWindows(
        [](HWND h, LPARAM p) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER))
                return TRUE;
            RECT r;
            if (!GetWindowRect(h, &r))
                return TRUE;
            long area = (r.right - r.left) * (r.bottom - r.top);
            auto *b = reinterpret_cast<Best *>(p);
            if (area > b->area)
                b->h = h, b->area = area;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&best));
    return best.area > 100 * 100 ? best.h : nullptr;
}

DWORD WINAPI keep_main(void *)
{
    for (;;) {
        bool want = bg_run;
        if (want && !keep_hwnd) {
            if (HWND h = keep_find_window()) {
                keep_unicode = IsWindowUnicode(h);
                WNDPROC old = keep_unicode ? WNDPROC(SetWindowLongPtrW(h, GWLP_WNDPROC, LONG_PTR(&keep_proc)))
                                           : WNDPROC(SetWindowLongPtrA(h, GWLP_WNDPROC, LONG_PTR(&keep_proc)));
                if (old) {
                    keep_orig = old;
                    keep_hwnd = h;
                    char title[80] = {};
                    GetWindowTextA(h, title, sizeof title);
                    LOG("keep running: game window found (\"%s\")", title);
                } else {
                    LOG("keep running in the background: could not hook the game window (error %lu)", GetLastError());
                    Sleep(10000);
                }
            }
        }
        keep_running_now = want && keep_hwnd;
        Sleep(want && !keep_hwnd ? 1000 : 500);
    }
}

// ---- keep the race running after a crash (our own method, also needs no other addon) ----------------------------------
// The game ends a single-player race when your car is terminally damaged: VehicleTerminalDamageSystem posts a
// MessageVehicleTerminallyDamaged on the message bus and the session reacts to it. The Ne_Post_BusMessage wrap at the end
// of this file drops that one message for your car (a car in human control, or the one we know is yours), so the race goes
// on; the wrecked car stays where it is and we spectate. The message's vtable is found from a code pattern at load.
uintptr_t kc_term_vt = 0;
uintptr_t kc_status_vt = 0;          // MessageVehicleStatusRequest (a car's result: 7 = retired)
std::atomic<bool> kc_retired_now{false};   // your retirement was just kept from ending the race (the tick tells you)
std::atomic<void *> kc_pit_system{nullptr};   // the pit lane system, seen on the game's own calls
thread_local bool kc_own_call = false;
int kc_check_car = -1;      // a car we sent to the garage: where it is 1.5 s later goes to the log
double kc_check_at = 0;
double kc_session_gone = 0;

bool mem_read(uintptr_t a, void *out, size_t n)
{
    SIZE_T got = 0;
    return a && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), out, n, &got) && got == n;
}

void kc_find()
{
    uintptr_t at = 0;
    int hits = swofty::api->scan(".xtls",
        "48 C7 44 24 28 00 00 00 00 48 8D 0D ?? ?? ?? ?? 48 89 4C 24 20 48 8B 4C 24 48 48 89 4C 24 30 48 8B 48 08 "
        "48 8D 54 24 20 E8 ?? ?? ?? ??", &at);
    if (hits == 1) {
        int32_t rel;
        if (mem_read(at + 12, &rel, 4))
            kc_term_vt = at + 16 + intptr_t(rel);
    }
    LOG("keep race: terminal damage message %s (matches %d)", kc_term_vt ? "found" : "NOT found", hits);
    // The status request site of Game::setLocalPlayersStatuses (the pause menu's Retire posts status 7 from it): the signature comes
    // from Terminal Damage by nyannoying, which posts the same message for its own retirement.
    uintptr_t site = 0;
    int h2 = swofty::api->scan(".xtls",
        "48 8B 0D ?? ?? ?? ?? 48 C7 84 24 90 00 00 00 00 00 00 00 48 8D 15 ?? ?? ?? ?? 48 89 94 24 88 00 00 00 89 84 24 "
        "98 00 00 00 48 8B 49 08 4C 89 F2 E8", &site);
    if (h2 == 1) {
        int32_t rel;
        if (mem_read(site + 0x16, &rel, 4))
            kc_status_vt = site + 0x1a + intptr_t(rel);
    }
    LOG("keep race: retirement message %s (matches %d)", kc_status_vt ? "found" : "NOT found", h2);
}

// ---- the UI registry (ported from AI Drive) ------------------------------------------------------------------------
// #session.spectator_mode.active decides whether the game shows the spectator HUD (hud_spectator_2). After the director
// is switched off the HUD stayed on screen, so the flag is also set to false through the game's own VM call.
using VmPath_t = void **(void *registry, void *root, const char *path);
using VmSetBool_t = void *(void *registry, void *parent, const char *name, uint8_t *value, int overwrite);
uintptr_t vm_registry = 0;
VmSetBool_t *vm_set_bool = nullptr;
VmPath_t *vm_path = nullptr;
bool vm_ready = false;

void vm_find()
{
    vm_registry = swofty::api->resolve("g_Vm_Registry");
    vm_set_bool = reinterpret_cast<VmSetBool_t *>(swofty::api->resolve("Vm_Set_Bool"));
    uintptr_t at = 0;
    int hits = swofty::api->scan(".xtls", "E9 ?? ?? ?? ?? 18 36 B8 0F 88 D1 41", &at);
    if (hits != 1) {
        uintptr_t reg = 0;
        hits = swofty::api->scan(".xtls", "41 57 41 56 41 55 41 54 56 57 55 53 48 81 EC 88 02 00 00 4C 89 C3", &reg);
        auto *t = hits == 1 ? reinterpret_cast<const uint8_t *>(reg - 0xCCE0) : nullptr;
        at = (t && t[-1] == 0xcc && t[0] == 0xe9) ? uintptr_t(t) : 0;
        hits = at ? 1 : 0;
    }
    vm_path = hits == 1 ? reinterpret_cast<VmPath_t *>(at) : nullptr;
    vm_ready = vm_registry && vm_set_bool && vm_path;
    LOG("UI registry: %s (registry %s, Vm_Set_Bool %s, node path %s)", vm_ready ? "ready" : "NOT available", vm_registry ? "ok" : "missing",
        vm_set_bool ? "ok" : "missing", vm_path ? "ok" : "missing");
}

bool vm_bool(const char *path, const char *leaf, bool value)
{
    if (!vm_ready)
        return false;
    void *reg = *reinterpret_cast<void **>(vm_registry);
    auto *root = reg ? *reinterpret_cast<uint8_t **>(static_cast<uint8_t *>(reg) + 8) : nullptr;
    void **node = root ? vm_path(reg, root + 8, path) : nullptr;
    if (!node || !*node)
        return false;
    uint8_t v = value;
    vm_set_bool(reg, static_cast<uint8_t *>(*node) + 8, leaf, &v, 1);
    return true;
}

// ---- HUD hide reasons (diagnostic) ------------------------------------------------------------------------------------
// The game keeps two dword masks of "reasons to hide the HUD" (struct at one fixed place, found from the code of
// Sess_SpectatorHud_Hide); the HUD shows only while its mask is 0. Known reason bits from the exe (who sets them):
// 0 session states (in game, spectating, garage, start lights), 1 pause, 4 pre-race, 5 doughnut, 6 spectator HUD hide (the
// one the Swofty event covers), 8 AI pit state change, 9 safety car tether, 10 controller flag change, 11-12 other.
std::atomic<int> hv_calls{0}, hv_forced{0};
std::atomic<int> hv_last_following{-1}, hv_last_visible{-1};
using HudUpdateFn = void (*)(void *);
HudUpdateFn hm_update = nullptr;   // the game's HUD visibility update, takes the struct
double hm_fix_at = 0;
int hm_fixes = 0;
uintptr_t hm_addr = 0;   // first mask; the second one is at +4
uint32_t hm_last[2] = {0xffffffff, 0xffffffff};

void hb_find();

void hm_find()
{
    uintptr_t at = 0;
    int hits = swofty::api->scan(".xtls",
        "8B 05 ?? ?? ?? ?? A8 40 0F 85 ?? ?? ?? ?? 80 3D ?? ?? ?? ?? 01 0F 85 ?? ?? ?? ?? B9 D4 00 00 00", &at);
    if (hits == 1) {
        int32_t rel;
        if (mem_read(at + 2, &rel, 4))
            hm_addr = at + 6 + intptr_t(rel) - 4;
    }
    LOG("HUD hide masks: %s (matches %d)", hm_addr ? "found" : "NOT found", hits);
    uintptr_t fn = 0;
    int h2 = swofty::api->scan(".xtls", "56 57 53 48 83 EC 30 48 89 CE 83 39 00 0F 94 44 24 2F 48 8B 79 68 48 85 FF 74 ?? 48 3B 3D ?? ?? ?? ??", &fn);
    if (h2 == 1)
        hm_update = reinterpret_cast<HudUpdateFn>(fn);
    LOG("HUD visibility update: %s (matches %d)", hm_update ? "found" : "NOT found", h2);
    hb_find();
}

void hm_watch()
{
    uint32_t m[2] = {0, 0};
    if (!hm_addr || !mem_read(hm_addr, m, 8))
        return;
    if (m[0] == hm_last[0] && m[1] == hm_last[1])
        return;
    hm_last[0] = m[0];
    hm_last[1] = m[1];
    static double window = 0;
    static int in_window = 0;
    if (now() - window > 1.0) {
        window = now();
        in_window = 0;
    }
    if (++in_window > 25)   // a burst: keep the log readable
        return;
    LOG("%s HUD HIDE REASONS: race-HUD mask %#x [%s] | spectator-HUD mask %#x [%s]", tstamp().c_str(), m[0], hm_text(m[0]).c_str(), m[1],
        hm_text(m[1]).c_str());
}


// The game sets reason 0 again and again from its session-state code ("or eax, 1; mov [mask], eax; ...; call update").
// Clearing the bit from outside lost every time (back within 0.3 s). So while we spectate, the immediate 1 in each of those
// instructions that writes one of the two masks is changed to 0, and changed back to 1 when spectating stops. The sites are
// found at load by scanning the game's code for exactly that instruction pair aimed at the two masks.
std::vector<uintptr_t> hb_sites;   // address of the immediate byte of each "or eax, 1" that writes a mask
bool hb_on = false;

void hb_find()
{
    if (!hm_addr)
        return;
    auto mod = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER *>(mod);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(mod + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE))
            continue;
        auto *b = reinterpret_cast<const uint8_t *>(mod + sec->VirtualAddress);
        size_t n = sec->Misc.VirtualSize;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(b, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT)
            continue;
        for (size_t k = 0; k + 9 <= n; k++) {
            // found live with the write watchpoint (F1_25.exe+0x2d66395 on the 2026-10-30 Steam build), the writer that
            // sets reason 0 every frame: 48 0F 44 DF = cmove rbx, rdi ; 80 0B 01 = or byte ptr [rbx], 1 ; EB = jmp
            if (b[k] == 0x48 && b[k + 1] == 0x0F && b[k + 2] == 0x44 && b[k + 3] == 0xDF && b[k + 4] == 0x80 && b[k + 5] == 0x0B &&
                b[k + 6] == 0x01 && b[k + 7] == 0xEB) {
                hb_sites.push_back(uintptr_t(b + k + 6));
                continue;
            }
            // 83 C8 01 = or eax, 1 ; 89 05 rel32 = mov [rip+rel32], eax
            if (b[k] != 0x83 || b[k + 1] != 0xC8 || b[k + 2] != 0x01 || b[k + 3] != 0x89 || b[k + 4] != 0x05)
                continue;
            int32_t rel;
            std::memcpy(&rel, b + k + 5, 4);
            uintptr_t target = uintptr_t(b + k + 9) + intptr_t(rel);
            if (target == hm_addr || target == hm_addr + 4)
                hb_sites.push_back(uintptr_t(b + k + 2));
        }
    }
    std::string list;
    for (auto a : hb_sites) {
        char t[24];
        snprintf(t, sizeof t, " %#llx", (unsigned long long)(a - 2 - mod));
        list += t;
    }
    LOG("HUD block: %zu place(s) in the game code set hide reason 0 (rva:%s)", hb_sites.size(), list.c_str());
}

void hb_set(bool on)
{
    if (on == hb_on || hb_sites.empty())
        return;
    int ok = 0;
    for (auto a : hb_sites) {
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void *>(a), 1, PAGE_EXECUTE_READWRITE, &old))
            continue;
        *reinterpret_cast<volatile uint8_t *>(a) = on ? 0x00 : 0x01;
        VirtualProtect(reinterpret_cast<void *>(a), 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void *>(a), 1);
        ok++;
    }
    hb_on = on;
    LOG("%s HUD block %s: %d of %zu place(s) %s", tstamp().c_str(), on ? "ON" : "OFF", ok, hb_sites.size(),
        on ? "no longer set reason 0" : "restored to the game's own code");
}

// While we spectate, reason 0 (set by the game's "in-game spectating" state) hides both HUDs: clear it and let the game
// refresh the HUD with its own update function. Only reason 0 is touched, and only while the director is on.
void hm_fix()
{
    if (!hm_addr || !hm_update)
        return;
    uint32_t m[2] = {0, 0};
    if (!mem_read(hm_addr, m, 8) || !((m[0] | m[1]) & 1u))
        return;
    if (now() - hm_fix_at < 0.25)
        return;
    hm_fix_at = now();
    InterlockedAnd(reinterpret_cast<volatile LONG *>(hm_addr), ~1L);
    InterlockedAnd(reinterpret_cast<volatile LONG *>(hm_addr + 4), ~1L);
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    hm_update(reinterpret_cast<void *>(hm_addr));
    QueryPerformanceCounter(&t1);
    uint32_t after[2] = {0, 0};
    mem_read(hm_addr, after, 8);
    hm_fixes++;
    if (hm_fixes <= 40 || hm_fixes % 20 == 0)
        LOG("%s HUD FIX #%d on thread %lu: reason 0 cleared (was %#x/%#x, now %#x/%#x), refresh call took %.3f ms", tstamp().c_str(), hm_fixes,
            GetCurrentThreadId(), m[0], m[1], after[0], after[1], double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart));
}

// The controller flags of the cars, read from the game ONE CAR AT A TIME (cf_pump) instead of on every question. The perf report of
// 0.1.6 (this addon took 10% of a core, with 11-60 ms ticks) came down to Car::control() calls: about 2.5 ms each, and the camera logic
// asked for several per tick (your car twice, the followed car twice, 32 cars once a second for the safety car). A car that has not
// been read yet counts as "not racing" for a moment.
struct CarCf {
    bool ok = false, human = false;
    uint32_t flags = 0;
    double t = 0;   // when it was read (0 = never)
};
CarCf g_cf[32];
long g_cf_calls = 0;
double g_cf_us = 0;

void cf_fetch(int c)
{
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    auto st = swofty::cars::live::Car(uint32_t(c)).control();
    QueryPerformanceCounter(&t1);
    CarCf &e = g_cf[c];
    e.ok = st.has_value();
    e.human = st && st->mode == swofty::sessions::Control::human;
    e.flags = st ? st->flags : 0;
    e.t = now();
    g_cf_calls++;
    g_cf_us += double(t1.QuadPart - t0.QuadPart) * 1e6 / double(f.QuadPart);
}

const CarCf &cf(uint32_t c)
{
    static const CarCf none;
    return c < 32 ? g_cf[c] : none;
}

// Your car about once a second, and (while spectating) `budget` other cars per call: the oldest one first, never-read ones first of all.
// Cars that do not exist answer "no controller" and are looked at again only every 15 s.
void cf_pump(int me, bool all, int budget)
{
    double t = now();
    if (me >= 0 && me < 32 && t - g_cf[me].t >= 1.0)
        cf_fetch(me);
    if (!all)
        return;
    for (int n = 0; n < budget; n++) {
        int pick = -1;
        double oldest = 1e18;
        for (int k = 0; k < 32; k++) {
            if (k == me)
                continue;
            const CarCf &e = g_cf[k];
            if (e.t != 0 && t - e.t < (e.ok ? 2.0 : 15.0))
                continue;
            if (e.t < oldest) {
                oldest = e.t;
                pick = k;
            }
        }
        if (pick < 0)
            return;
        cf_fetch(pick);
    }
}

bool car_racing(uint32_t car)
{
    // a car that is still racing: not retired (bit 4), not in the pit lane (bit 0), no terminal damage (bit 9)
    const CarCf &s = cf(car);
    return s.ok && (s.flags & ((1u << 0) | (1u << 4) | (1u << 9))) == 0;
}

// the safety car is a vehicle too (controller flag SAFETY_CAR, bit 11): never a car to move the camera to by itself
bool is_safety_car(uint32_t car)
{
    const CarCf &s = cf(car);
    return s.ok && (s.flags & (1u << 11)) != 0;
}

// a car the camera may be moved to by itself: racing and not the safety car
bool watchable(uint32_t car)
{
    return car_racing(car) && !is_safety_car(car);
}

double ret_stay_s()
{
    std::string_view s = retired_stay;
    return s == "10" ? 10.0 : s == "20" ? 20.0 : s == "30" ? 30.0 : 0.0;
}

void ret_note(int car, const char *how)
{
    if (car < 0 || car >= 32 || car == g_player.load())
        return;
    double z = 0;
    if (!g_ret_t[car].compare_exchange_strong(z, now()))
        return;
    LOG("%s RETIRED CAR %d: retired (seen from %s)", tstamp().c_str(), car, how);
    // the flags come before the RTMT event (up to 5 s on the UDP feed): the director hears of it now. The later event is not
    // shown twice (a car shown for an incident waits 50 s).
    if (tvd_enabled() && std::strcmp(how, "RTMT event") != 0) {
        uint8_t ev[36] = {};
        ev[0] = 2026 & 0xff, ev[1] = 2026 >> 8, ev[6] = 3;
        std::memcpy(ev + 29, "RTMT", 4);
        ev[33] = uint8_t(car), ev[34] = 255;
        g_tvd.feed_event(ev, int(sizeof ev), now());
    }
}

// every 0.25 s in a race: a car whose retired / terminal damage flag came on retired now (this is the fastest signal); held garage
// calls whose time is up go through now
void ret_tick()
{
    static double next = 0;
    if (now() < next)
        return;
    next = now() + 0.25;
    int st = g_session_type.load();
    if (st == 2 || st == 3 || st < 0)
        for (uint32_t c = 0; c < 32; c++) {
            const CarCf &s = cf(c);
            if (s.ok && !s.human && (s.flags & ((1u << 4) | (1u << 9))))
                ret_note(int(c), "its controller flags");
        }
    void *due_sys[32] = {};
    {
        std::lock_guard<std::mutex> g(g_ret_mu);
        for (int c = 0; c < 32; c++)
            if (g_ret_hold[c].due > 0 && now() >= g_ret_hold[c].due) {
                due_sys[c] = g_ret_hold[c].sys;
                g_ret_hold[c] = {};
            }
    }
    for (int c = 0; c < 32; c++)
        if (due_sys[c] && swofty::game::Game_Pitlane_SetVehicleStatus.address()) {
            kc_own_call = true;
            uint64_t r = swofty::game::Game_Pitlane_SetVehicleStatus(due_sys[c], uint64_t(c), 9);
            kc_own_call = false;
            LOG("%s RETIRED CAR %d: now sent to its garage (the held call), returned %llu", tstamp().c_str(), c, (unsigned long long)r);
        }
}

bool ai_driving()
{
    if (!ai_event)
        ai_event = OpenEventA(SYNCHRONIZE, FALSE, "kizi.ai-drive.active");
    return ai_event && WaitForSingleObject(ai_event, 0) == WAIT_OBJECT_0;
}

swofty::spectator::Camera camera_wanted()
{
    // only the starting camera: change it in the game with its own key, it is not set again while you spectate
    return swofty::spectator::Camera::broadcast;
}

void toast(const char *text, const char *detail)
{
    auto r = swofty::hud::toast(text, detail, 3.0f);
    if (r != swofty::hud::Result::ok)
        LOG("toast not shown (%s): %s", swofty::hud::name(r), text);
}

// Presses the game's change-camera key once (as a scan code, so the game sees it like a real key): after the director is
// off the camera stays where spectating left it until that key is pressed (as the old AI Drive found).
DWORD WINAPI camera_key_thread(void *vk)
{
    UINT code = MapVirtualKeyW(UINT(reinterpret_cast<uintptr_t>(vk)), MAPVK_VK_TO_VSC);
    INPUT in[2] = {};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wScan = in[1].ki.wScan = WORD(code);
    in[0].ki.dwFlags = KEYEVENTF_SCANCODE;
    in[1].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(1, &in[0], sizeof(INPUT));
    Sleep(60);
    SendInput(1, &in[1], sizeof(INPUT));
    return 0;
}

int camera_vk()
{
    std::string_view k = camera_key;
    if (k.size() == 1 && k[0] >= 'A' && k[0] <= 'Z')
        return k[0];
    if (k.size() >= 2 && k[0] == 'F') {
        int n = std::atoi(std::string(k.substr(1)).c_str());
        if (n >= 1 && n <= 12)
            return VK_F1 + n - 1;
    }
    return 0;   // "none"
}

// Sends your wrecked car to its garage with the game's own pit lane call (status 9 = in the garage), the same call the game
// makes for a car that ends its session in the pits. The pit lane system pointer is taken from the game's own calls to it.
void toast(const char *text, const char *detail);

#if KIZI_PARK
// ---- park at the safety car's spot (a car with no garage, like the extra F1 World entry) -----------------------------------
// The game gives a garage to each team of the season's team list, so a car that is not in it stays on the grid. This places the car
// at the safety car's parking spot in the pit lane instead, with the game's own placement request (Game_Place_Vehicle, the call its
// pit lane placements use), a few metres behind the safety car. The safety car is the one vehicle in the game's vehicle table that
// is allocated apart from the race cars (its pointer is far from the one before it). After the first placement the car is pinned to
// its spot until the session ends or restarts: four times a second its position is read, and when it is more than 0.6 m off (the
// game's pit lane AI creeps, or the game puts cars back on the grid when the race starts) it is placed again with zero speed.
// The car is first set to pit state 9 (in the garage) with the game's own pit lane call, and that state is held (kc_parked): the game's
// auto-reset to track (Game_AutoResetToTrack_StartTimer) only watches cars on track (pit state 1), a slow car off the track surface
// gets a timer and then RESET_TO_TRACK plus a teleport back to the track. A garage-state car is not watched.
// With "park_control" (off by default) the car is also given back to you (human controller) the way Manual Pit Lane does it, so the game's pit lane AI
// does not drive it: the PIT_LANE flag of its ControllerSet is cleared and its control mode set to 0. The mode is stored scrambled
// (mode = [set+0x10] xor [set+0x18], both rewritten by the game when it changes), and writing it with a stale key made a garbage
// mode and crashed Sess_ControllerSystem_ApplyInputs once. So the mode is written with a compare-and-swap on the mode dword and then
// read back against the key again until it decodes to 0. Only when no other flag is set. Keep Manual Pit Lane off for this car.
uintptr_t pk_table = 0;                  // vehicle table: pk_table + 8 * vehicle id = vehicle*
bool pk_table_tried = false;
int pk_hold_car = -1;
double pk_hold_next = 0, pk_log_at = 0;
int pk_fixes = 0;
float pk_worst = 0;
float pk_target[16];

uint64_t pk_vehicle(int i)
{
    uint64_t v = 0;
    return pk_table && i >= 0 && i < 32 && mem_read(pk_table + 8 * uintptr_t(i), &v, 8) ? v : 0;
}

// the vehicle's physics transform: 16 floats at [vehicle+0x558]+0x190, rows left / up / forward / position
bool pk_matrix(uint64_t veh, float m[16])
{
    uint64_t phys = 0;
    return veh && mem_read(veh + 0x558, &phys, 8) && phys && mem_read(phys + 0x190, m, 64);
}

float pk_behind_m()
{
    float v = float(std::atof(std::string(park_behind.get()).c_str()));
    return v < 0 ? 0 : v > 30 ? 30 : v;
}

bool park_pit(int me, const char *why)
{
    if (!swofty::game::Game_Place_Vehicle.address()) {
        LOG("%s PARK: Game_Place_Vehicle is not bound on this build: nothing moved", tstamp().c_str());
        return false;
    }
    if (!pk_table && !pk_table_tried) {
        pk_table_tried = true;
        uintptr_t at = 0;
        int hits = swofty::api->scan(".xtls", "48 8D 05 ?? ?? ?? ?? 48 8B 0C F8 48 85 C9 0F 84 ?? ?? ?? ?? 4C 8B B1", &at);
        int32_t d = 0;
        if (hits >= 1 && mem_read(at + 3, &d, 4))
            pk_table = at + 7 + intptr_t(d);
        LOG("%s PARK: vehicle table %s (matches %d)", tstamp().c_str(), pk_table ? "found" : "NOT found", hits);
    }
    uint64_t mine = pk_vehicle(me);
    int sc = -1;
    uint64_t prev = 0;
    float sm[16];
    for (int i = 0; i < 32 && sc < 0; i++) {
        uint64_t v = pk_vehicle(i);
        if (!v)
            continue;
        uint64_t gap = prev ? (v > prev ? v - prev : prev - v) : 0;
        if (prev && gap > 0x1000000 && pk_matrix(v, sm))
            sc = i;
        prev = v;
    }
    if (!mine || sc < 0) {
        LOG("%s PARK: no safety car vehicle found in the vehicle table (your car %d %s): nothing moved", tstamp().c_str(), me,
            mine ? "found" : "not found");
        return false;
    }
    float mm[16] = {};
    pk_matrix(mine, mm);
    float back = pk_behind_m();
    memcpy(pk_target, sm, sizeof pk_target);
    // rows 0..2 = the axes, row 3 = position; forward = row 2
    pk_target[12] -= sm[8] * back;
    pk_target[13] -= sm[9] * back;
    pk_target[14] -= sm[10] * back;
    LOG("%s PARK: car %d at %.1f, %.1f, %.1f -> safety car (vehicle %d) at %.1f, %.1f, %.1f, %.0f m behind it: %.1f, %.1f, %.1f (%s)",
        tstamp().c_str(), me, mm[12], mm[13], mm[14], sc, sm[12], sm[13], sm[14], back, pk_target[12], pk_target[13], pk_target[14], why);
    // priority 5 beats the game's own pit lane placements (3); flags 0x40 = zero the velocity
    swofty::game::Game_Place_Vehicle(reinterpret_cast<void *>(mine), "kizi-spectator-park", 5, pk_target, pk_target, 0.0f, 0x40);
    pk_hold_car = me;
    pk_hold_next = now() + 0.25;
    pk_log_at = now() + 5.0;
    pk_fixes = 0;
    pk_worst = 0;
    return true;
}

// --- the controller set of your car (the car table, found in the game's code as Manual Pit Lane does) -----------------------
std::vector<kizi::CarTable> pk_tables;
bool pk_tables_tried = false;
int pk_pit_bit = 0;
double pk_ctl_next = 0, pk_ctl_log = 0;
int pk_ctl_given = 0;

uintptr_t pk_set(int vid, const kizi::CarTable **table)
{
    for (const auto &t : pk_tables) {
        uintptr_t mgr = kizi::q64(t.global);
        uint64_t b = mgr ? kizi::q64(mgr + t.vec) : 0, e = mgr ? kizi::q64(mgr + t.vec + 8) : 0;
        if (b && e > b && vid >= 0 && uint64_t(vid) < (e - b) / 8)
            if (uint64_t set = kizi::q64(b + 8 * uintptr_t(vid))) {
                *table = &t;
                return set;
            }
    }
    return 0;
}

// The game's PIT_LANE flag is cleared (an atomic AND), then, only when no other flag wants the AI, the mode is set to 0.
bool pk_make_human(uintptr_t set, const kizi::CarTable &t)
{
    volatile LONG *flags = reinterpret_cast<volatile LONG *>(set + kizi::CS_FLAGS);
    LONG bit = LONG(1u << pk_pit_bit);
    if (*flags & bit)
        InterlockedAnd(flags, ~bit);
    if (*flags)
        return false;   // another flag (not started, safety car...) wants the AI
    volatile LONG *mode = reinterpret_cast<volatile LONG *>(set + t.mode);
    volatile LONG *key = reinterpret_cast<volatile LONG *>(set + t.key);
    for (int tries = 0; tries < 24; tries++) {
        LONG k = *key, cur = *mode;
        if ((uint32_t(cur) ^ uint32_t(k)) == 0)
            return true;   // already you (the game may have rewritten both in the meantime: that decodes right)
        InterlockedCompareExchange(mode, k, cur);   // mode = 0 xor key, only if the mode dword is still what we read
    }
    return (uint32_t(*mode) ^ uint32_t(*key)) == 0;
}

void pk_find_tables()
{
    if (pk_tables_tried)
        return;
    pk_tables_tried = true;
    pk_tables = kizi::find_car_tables(kizi::image_ranges(true));
    int bit = kizi::controller_flag_bit(kizi::image_ranges(false), "PIT_LANE");
    pk_pit_bit = bit >= 0 && bit < 32 ? bit : 0;
    LOG("%s PARK: %zu car table(s) found, PIT_LANE = bit %d (%s)", tstamp().c_str(), pk_tables.size(), pk_pit_bit,
        bit >= 0 ? "from the flag names" : "assumed");
}

void pk_control_tick()
{
    if (!park_control || pk_hold_car < 0 || now() < pk_ctl_next)
        return;
    pk_ctl_next = now() + 0.05;
    pk_find_tables();
    const kizi::CarTable *t = nullptr;
    uintptr_t set = pk_set(pk_hold_car, &t);
    if (!set || !t)
        return;
    uint32_t fl = kizi::u32(set + kizi::CS_FLAGS), mode = kizi::u32(set + t->mode) ^ kizi::u32(set + t->key);
    if (mode > 1)
        return;   // not a valid mode right now (the game is rewriting it): leave it alone
    if (((fl >> pk_pit_bit) & 1) || (mode != 0 && fl == 0)) {
        if (pk_make_human(set, *t))
            pk_ctl_given++;
    }
    if (now() >= pk_ctl_log) {
        pk_ctl_log = now() + 5.0;
        if (pk_ctl_given)
            LOG("%s PARK: car %d given back to you (human controller) %d time(s) in the last 5 s", tstamp().c_str(), pk_hold_car, pk_ctl_given);
        pk_ctl_given = 0;
    }
}

// Logs every change of the parked car's controller flags and mode, to see if the game's auto-reset (flag RESET_TO_TRACK, bit 15) has it.
void pk_watch()
{
    static double next = 0;
    static uint32_t last_fl = ~0u, last_mode = ~0u;
    if (pk_hold_car < 0 || now() < next)
        return;
    next = now() + 0.25;
    pk_find_tables();
    const kizi::CarTable *t = nullptr;
    uintptr_t set = pk_set(pk_hold_car, &t);
    if (!set || !t)
        return;
    uint32_t fl = kizi::u32(set + kizi::CS_FLAGS), mode = kizi::u32(set + t->mode) ^ kizi::u32(set + t->key);
    if (fl != last_fl || mode != last_mode) {
        LOG("%s PARK: car %d controller flags %#x -> %#x, mode %u -> %u%s", tstamp().c_str(), pk_hold_car, last_fl, fl, last_mode, mode,
            (fl & 0x8000) ? "  <- RESET_TO_TRACK: the game's auto-reset has the car" : "");
        last_fl = fl;
        last_mode = mode;
    }
}

// Pins the car to its spot: place it again whenever it is more than 0.6 m away (checked four times a second).
void pk_tick()
{
    pk_control_tick();
    pk_watch();
    if (pk_hold_car < 0 || now() < pk_hold_next)
        return;
    pk_hold_next = now() + 0.25;
    uint64_t v = pk_vehicle(pk_hold_car);
    float m[16];
    if (!v || !pk_matrix(v, m))
        return;
    float dx = m[12] - pk_target[12], dz = m[14] - pk_target[14];
    float away = std::sqrt(dx * dx + dz * dz);
    if (away > 0.6f) {
        swofty::game::Game_Place_Vehicle(reinterpret_cast<void *>(v), "kizi-spectator-park", 5, pk_target, pk_target, 0.0f, 0x40);
        pk_fixes++;
        pk_worst = std::max(pk_worst, away);
    }
    if (now() >= pk_log_at) {
        pk_log_at = now() + 5.0;
        if (pk_fixes)
            LOG("%s PARK: car %d held at its spot: %d correction(s) in the last 5 s, the largest %.1f m", tstamp().c_str(), pk_hold_car, pk_fixes, pk_worst);
        pk_fixes = 0;
        pk_worst = 0;
    }
}

#endif  // KIZI_PARK

// Sends car v to its garage (status 9 = in the garage) with the game's own pit lane call and keeps it there.
bool kc_garage_car(int v, const char *why)
{
    void *sys = kc_pit_system.load();
    if (v < 0 || v >= 32)
        return false;
    if (!sys || !swofty::game::Game_Pitlane_SetVehicleStatus.address()) {
        static double last = 0;
        if (now() - last > 5.0) {
            last = now();
            LOG("%s GARAGE: can't send car %d yet (%s)", tstamp().c_str(), v, sys ? "call not bound" : "the pit lane system has not been seen yet");
        }
        return false;
    }
    kc_own_call = true;
    uint64_t r = swofty::game::Game_Pitlane_SetVehicleStatus(sys, uint64_t(v), 9);
    kc_own_call = false;
    kc_check_car = int(v);
    kc_check_at = now() + 1.5;
    kc_parked |= 1u << v;
    LOG("%s GARAGE: car %d sent to the garage (%s), call returned %llu", tstamp().c_str(), v, why, (unsigned long long)r);
    return true;
}

// Your car: the player index of the telemetry feed (needs the game's UDP telemetry), else the car in human control.
int sg_find_me(char *how, size_t n)
{
    // The car under human control comes first: the game's own controller table is always right. The entrants list can number the
    // cars differently (a grid with an extra car through the custom-team list put the human at 20 when it was 22, and the wrong
    // team's car was parked).
    for (int c = 0; c < 32; c++)
        if (auto st = swofty::cars::live::Car(uint32_t(c)).control())
            if (st->mode == swofty::sessions::Control::human) {
                snprintf(how, n, "human controller on car %d", c);
                return c;
            }
    {
        std::lock_guard<std::mutex> g(g_entrants_mu);
        for (const auto &e : g_entrants)
            if (e.human && e.car >= 0 && e.car < 32) {
                snprintf(how, n, "entrants list: human car %d, team '%s'", e.car, e.team.c_str());
                return e.car;
            }
    }
    swofty::telemetry::SessionState ss{};
    auto r = swofty::telemetry::session(&ss);
    if (r == swofty::telemetry::Result::ok && ss.participant_count > 0 && ss.player_index < 32) {
        snprintf(how, n, "telemetry player index %u of %u", ss.player_index, ss.participant_count);
        return int(ss.player_index);
    }
    for (int c = 0; c < 32; c++)
        if (auto st = swofty::cars::live::Car(uint32_t(c)).control())
            if (st->mode == swofty::sessions::Control::human) {
                snprintf(how, n, "human controller on car %d", c);
                return c;
            }
    size_t count = 0;
    {
        std::lock_guard<std::mutex> g(g_entrants_mu);
        count = g_entrants.size();
    }
    snprintf(how, n, "no entrants list yet (%zu), telemetry %s, no human controller seen", count, swofty::telemetry::name(r));
    return -1;
}

// Your teammate: the other car with your team id in the entrants list.
int sg_find_mate(int me, bool *guessed)
{
    *guessed = false;
    {
        std::lock_guard<std::mutex> g(g_entrants_mu);
        std::string team;
        for (const auto &e : g_entrants)
            if (e.car == me)
                team = e.team;
        if (!team.empty())
            for (const auto &e : g_entrants)
                if (e.car != me && e.car >= 0 && e.car < 32 && e.team == team)
                    return e.car;
    }
    // No team data (the entrants list and the telemetry feed are empty on this setup). The cars of a team sit next to each
    // other in the game's car order (0-1, 2-3, ... and the F1 World cars 22-23): your teammate is the other car of your pair.
    // Your own car was the second of its pair in every log so far (21, 19, 21, 23), so this guess is the first one.
    int mate = me ^ 1;
    if (mate < 32)
        if (auto st = swofty::cars::live::Car(uint32_t(mate)).control())
            if (st->mode != swofty::sessions::Control::human) {
                *guessed = true;
                return mate;
            }
    return -1;
}

void kc_garage(const char *why)
{
    int v = kc_vehicle.load();
    void *sys = kc_pit_system.load();
    if (v < 0)
        return;
    if (!sys || !swofty::game::Game_Pitlane_SetVehicleStatus.address()) {
        static double last = 0;
        if (now() - last > 5.0) {
            last = now();
            LOG("%s GARAGE: can't send car %d yet (%s)", tstamp().c_str(), v, sys ? "call not bound" : "the pit lane system has not been seen yet");
        }
        return;
    }
    kc_own_call = true;
    uint64_t r = swofty::game::Game_Pitlane_SetVehicleStatus(sys, uint64_t(v), 9);
    kc_own_call = false;
    kc_check_car = int(v);
    kc_check_at = now() + 1.5;
    kc_garaged = true;
    LOG("%s GARAGE: car %d sent to the garage (%s), call returned %llu", tstamp().c_str(), v, why, (unsigned long long)r);
    toast("CAR IN THE GARAGE", "THE RACE GOES ON");
}

// Gives the game its own HUD back: spectator mode flag off in the UI registry, then the game recomputes the HUD visibility.
bool g_end_hid = false;   // the race HUD was left hidden at the end of a race (podium, cutscene): given back at the next cleanup
void hud_cleanup(const char *why, bool was_active, bool keep_hidden = false);

void spectate_off(const char *why, bool race_end)
{
    if (!active) {
        hud_cleanup(why, false);
        return;
    }
    auto r = swofty::spectator::set_active(false);
    LOG("spectate OFF (%s): set_active(false) -> %s", why, swofty::result_name(r));
    hb_set(false);
    active = false;
    g_watching = false;
    hud_keep = false;
    tries = 0;
    last_following = -2;
    g_tvd.drop_shot();
    hud_cleanup(why, true, race_end);
    g_spec_t0 = 0;
}

void hud_cleanup(const char *why, bool was_active, bool keep_hidden)
{
    bool ok = vm_bool("session.spectator_mode", "active", false);
    bool menu = vm_bool("view_model_data.hud_spectator_2.content.spectator_menu_panel", "is_open", false);
    uint32_t m[2] = {0, 0};
    if (hm_addr)
        mem_read(hm_addr, m, 8);
    // At the end of a race the game shows the podium or a cutscene: the spectator HUD goes, but the player's race HUD must not come
    // back (the masks stay as they are, no recompute) until the next race start
    if (hm_update && hm_addr && !keep_hidden)
        hm_update(reinterpret_cast<void *>(hm_addr));
    // With the director off nothing calls the game's "hide the spectator HUD" any more, so the last "show" stays on screen:
    // call it once (hud_keep is already false, so our own hud.spectator.visible handler leaves it alone).
    bool hid = false;
    if (was_active && swofty::game::Sess_SpectatorHud_Hide.address()) {
        swofty::game::Sess_SpectatorHud_Hide();
        hid = true;
    }
    // The game's hide function leaves reason 6 on in both masks (nothing clears it while the director is off): that hid the
    // race HUD for good. Clear it again and let the game recompute the visibility.
    if (keep_hidden)
        g_end_hid = hid || g_end_hid;
    else if (g_end_hid && was_active == false) {   // a later cleanup (restart): the HUD is given back now
        hid = true;
        g_end_hid = false;
    } else if (hid) {
        g_end_hid = false;
    }
    if (hid && hm_addr && !keep_hidden) {
        InterlockedAnd(reinterpret_cast<volatile LONG *>(hm_addr), ~0x40L);
        InterlockedAnd(reinterpret_cast<volatile LONG *>(hm_addr + 4), ~0x40L);
        if (hm_update)
            hm_update(reinterpret_cast<void *>(hm_addr));
    }
    LOG("%s HUD CLEANUP (%s): spectator_mode.active=false %s, menu closed %s, masks %#x/%#x, visibility refreshed %s, game's HUD hide called %s",
        tstamp().c_str(), why, ok ? "set" : "FAILED", menu ? "yes" : "no", m[0], m[1], hm_update ? "yes" : "no", hid ? "yes" : "NO (not bound)");
    if (was_active && !keep_hidden) {   // the camera key and the mask log only make sense when the director really was on (not at the podium)
        cam_kick_at = now() + 0.5;
        after_off_log = now() + 0.6;
    }
}

// Terminal Damage (nick.terminal-damage-probe by nyannoying) keeps your car after a crash by itself (turn our "keep the race going"
// off then). Its published state API (terminal_damage_api.h, version 1: TerminalDamageGetApi in terminal_damage_probe.dll) says when
// your car is out: states 3 retiring, 4 in the garage, 5 retired. Only the layout is mirrored here; nothing happens without the addon.
struct TdState {
    uint32_t size, state;
    int32_t vehicle_id;
    uint32_t damage_mask, player_out, reserved;
};
struct TdApiV1 {
    uint32_t version, size;
    int (*get_state)(TdState *out, uint32_t out_size);
    uint64_t (*subscribe)(void (*)(const TdState *, void *), void *);
    void (*unsubscribe)(uint64_t);
};

// true while Terminal Damage says your car is out of the race (polled twice a second)
bool td_out()
{
    static const TdApiV1 *api = nullptr;
    static double look_at = 0, poll_at = 0;
    static bool out = false, logged = false;
    static uint32_t last_state = 99;
    double t = now();
    if (!api) {
        if (t < look_at)
            return false;
        look_at = t + 5.0;
        HMODULE m = GetModuleHandleW(L"terminal_damage_probe.dll");
        if (!m)
            return false;
        using GetApi = const TdApiV1 *(*)(uint32_t);
        auto get = reinterpret_cast<GetApi>(reinterpret_cast<void *>(GetProcAddress(m, "TerminalDamageGetApi")));
        api = get ? get(1) : nullptr;
        if (api && (!api->get_state || api->size < sizeof(TdApiV1)))
            api = nullptr;
        if (!logged) {
            logged = true;
            LOG("Terminal Damage found: %s", api ? "its state API v1 tells us when your car is out (spectating starts then)"
                                                 : "no state API v1 (an older or newer version): press your spectate key after a DNF");
        }
        if (!api)
            return false;
    }
    if (t < poll_at)
        return out;
    poll_at = t + 0.5;
    TdState st{};
    st.size = sizeof st;
    if (!api->get_state(&st, sizeof st))
        return out = false;
    int me = g_player.load();
    bool mine = st.vehicle_id < 0 || me < 0 || st.vehicle_id == me;
    out = mine && st.state >= 3 && st.state <= 5;
    if (st.state != last_state) {
        last_state = st.state;
        LOG("%s Terminal Damage: your car (vehicle %d) state %u%s", tstamp().c_str(), st.vehicle_id, st.state,
            out ? " = out: spectating starts" : "");
    }
    if (out && me < 0 && st.vehicle_id >= 0) {
        g_player = st.vehicle_id;
        LOG("your car is vehicle %d (learnt from Terminal Damage)", st.vehicle_id);
    }
    return out;
}

// The game's own spectator HUD (its broadcast tower and cards) while watching: kept up by us (the game hides it), or left hidden so a
// broadcast overlay addon draws alone. Auto = hidden while Swofty's F1 Broadcast Overlay is loaded (it replaces the race HUD only, so
// the game's spectator HUD stayed under it, e.g. the fastest lap card).
bool game_hud_on()
{
    std::string_view m = spect_hud;
    if (m == "show")
        return true;
    if (m == "hide")
        return false;
    static double next = 0;
    static bool fbo = false;
    if (now() >= next) {
        next = now() + 5.0;
        bool was = fbo;
        fbo = GetModuleHandleW(L"f1_broadcast_overlay.dll") != nullptr;
        if (fbo != was)
            LOG("F1 Broadcast Overlay %s: the game's spectator HUD is %s while watching", fbo ? "loaded" : "not loaded", fbo ? "left hidden" : "kept up");
    }
    return !fbo;
}

void spectate_on(const char *why)
{
    if (active || now() < next_try)
        return;
    next_try = now() + 1.0;
    auto r = swofty::spectator::set_active(true);
    if (r != swofty::Result::ok) {
        static double said = 0;   // once every 10 s: before a session is live the core answers "late" for as long as you wait
        if (now() - said > 10.0) {
            said = now();
            LOG("spectate ON (%s): set_active(true) -> %s (will try again every second; this line every 10 s)", why, swofty::result_name(r));
        }
        return;
    }
    LOG("spectate ON (%s): set_active(true) -> ok", why);
    active = true;
    g_watching = true;
    hud_keep = game_hud_on();
    act_started = now();
    g_spec_t0 = now();
    hm_fixes = 0;
    cam_kick_at = 0;   // spectating is on again: no camera key from an earlier switch-off
    auto c = swofty::spectator::set_camera(camera_wanted());
    LOG("starting camera broadcast: set_camera -> %s", swofty::result_name(c));
}

// Your car: the one car in human control, looked for a few seconds after the session started (never during the setup of it).
// Found before AI Drive takes the car, so "keep the race running" still knows your car while the AI drives it.
// A small timer of the addon's own work (the launcher's perf report showed 0.2 to 0.8 ms per frame): sections are added up and one
// line "PERF" is written to the log every 60 s. 0 = the whole on_frame, 1 = the key check, 2 = the tick, 3 = learn_me, 4 = the
// session-over check, 5 = the garage start flow, 6 = the AI Drive event, 7 = the part that only runs while spectating.
struct Perf {
    double us[10];
    long n[10];
    double worst[10];
};
Perf g_perf = {};

LARGE_INTEGER perf_now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t;
}

void perf_add(int i, LARGE_INTEGER t0)
{
    static double per_us = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e6 / double(f.QuadPart);
    }();
    double us = double(perf_now().QuadPart - t0.QuadPart) * per_us;
    g_perf.us[i] += us;
    g_perf.n[i]++;
    if (us > g_perf.worst[i])
        g_perf.worst[i] = us;
}

struct PerfScope {
    int i;
    LARGE_INTEGER t0;
    explicit PerfScope(int i_) : i(i_), t0(perf_now()) {}
    ~PerfScope() { perf_add(i, t0); }
};

long bp_pages_built();   // broadcast_panel.hpp
double bp_pages_avg_us();
void bp_pages_reset();

void perf_report()
{
    static double next = 0;
    if (now() < next)
        return;
    bool first = next == 0;
    next = now() + 60.0;
    if (first)
        return;
    auto avg = [](int i) { return g_perf.n[i] ? g_perf.us[i] / double(g_perf.n[i]) : 0.0; };
    LOG("PERF last 60 s: on_frame avg %.0f us over %ld calls (worst %.1f ms) = %.2f ms/s; key check %.0f us; tick avg %.0f us over %ld (worst %.1f ms): "
        "learn %.0f, session-over %.0f, garage start %.0f, AI Drive event %.0f, while spectating %.0f, car flag reads %.0f us; web panel hook %.0f us "
        "(worst %.1f ms); car flag reads %ld (avg %.0f us each); panel pages built %ld (avg %.0f us, own thread)",
        avg(0), g_perf.n[0], g_perf.worst[0] / 1000.0, g_perf.us[0] / 1000.0 / 60.0, avg(1), avg(2), g_perf.n[2], g_perf.worst[2] / 1000.0, avg(3), avg(4),
        avg(5), avg(6), avg(7), avg(9), avg(8), g_perf.worst[8] / 1000.0, g_cf_calls, g_cf_calls ? g_cf_us / double(g_cf_calls) : 0.0, bp_pages_built(),
        bp_pages_avg_us());
    g_cf_calls = 0;
    g_cf_us = 0;
    bp_pages_reset();
    g_perf = Perf{};
}

void learn_me()
{
    if (g_player.load() >= 0 || !sess_t0 || now() - sess_t0 < 4.0 || now() < next_learn)
        return;
    next_learn = now() + 1.0;
    for (int c = 0; c < 32; c++)
        if (auto st = swofty::cars::live::Car(uint32_t(c)).control())
            if (st->mode == swofty::sessions::Control::human) {
                g_player = c;
                LOG("your car is vehicle %d (the car in human control)", c);
                return;
            }
}

// The bit of the CUTSCENE controller flag (set on your car at the podium, in the results and in cutscenes; AI Drive uses it too),
// looked up by name once; -1 = not found (the older "director follows nobody" check stays the fallback).
int cutscene_bit()
{
    static int bit = -2;
    static double next = 0;
    if (bit >= 0 || (bit == -1 && now() < next))
        return bit;
    bit = kizi::controller_flag_bit(kizi::image_ranges(false), "CUTSCENE");
    if (bit >= 32)
        bit = -1;
    next = now() + 60.0;
    LOG("%s CUTSCENE flag: %s", tstamp().c_str(), bit >= 0 ? ("bit " + std::to_string(bit)).c_str() : "not found (the old end-of-race check is used)");
    return bit;
}

// A flashback since the crash at `since`: the game's FLBK event on the UDP feed, or the session clock running again from an earlier
// time (Swofty's telemetry, no UDP needed). Watching an instant replay and leaving it without a flashback brings the clock back to where
// it was, so the earlier time must hold, and the clock run on from it, for 2 s.
bool kc_flashback(double since)
{
    if (g_flashback_t.load() > since) {
        LOG("%s keep race: the game reported a flashback (UDP event FLBK)", tstamp().c_str());
        return true;
    }
    static double for_crash = -1, back_t = 0;
    static float top = -1, back_st = 0;
    if (for_crash != since) {
        for_crash = since;
        top = -1;
        back_t = 0;
    }
    swofty::telemetry::SessionState ss{};
    if (swofty::telemetry::session(&ss) != swofty::telemetry::Result::ok)
        return false;
    float st = ss.session_time;
    if (top >= 0 && st + 0.5f < top) {
        if (back_t == 0) {
            back_t = now();
            back_st = st;
        } else if (now() - back_t >= 2.0 && st > back_st + 1.0f) {
            LOG("%s keep race: flashback seen (session clock %.1f s -> %.1f s and running)", tstamp().c_str(), top, back_st);
            return true;
        }
    } else {
        back_t = 0;   // not back (any more): a replay that was only watched
        top = std::max(top, st);
    }
    return false;
}

// After your crash (the message was dropped): watching starts at once, after a wait that leaves time for a flashback, or only with your
// spectate key (crash_watch). While it waits, a flashback undoes the crash and the race is yours again. Pressing the key off after a crash
// (state 2) holds it: the wreck stays where it is until you press the key again, and a flashback still undoes the crash.
void kc_crash_tick()
{
    if (kc_retired_now.exchange(false)) {
        user_off = false;   // retiring is your choice to watch now, also after the key switched watching off
        toast("YOU RETIRED", "THE RACE GOES ON: WATCH THE REST");
    }
    if (!kc_broken.load() || kc_watch.load() == 1)
        return;
    double crash = kc_crash_t.load(), t = now();
    std::string_view cw = crash_watch;
    double wait = cw == "10" ? 10.0 : cw == "20" ? 20.0 : cw == "key" ? -1.0 : 0.0;
    int state = kc_watch.load();
    static double told = 0;
    if (state == 0 && wait != 0 && told != crash) {
        told = crash;
        std::string key{std::string_view(hotkey)};
        std::string detail = wait > 0 ? "FLASHBACK NOW, OR WATCH IN " + std::to_string(int(wait)) + " S" : "FLASHBACK, OR PRESS " + key + " TO WATCH";
        LOG("%s keep race: your car is out, watching %s", tstamp().c_str(), wait > 0 ? ("starts in " + std::to_string(int(wait)) + " s unless you use a flashback").c_str()
                                                                                       : "starts when you press your spectate key");
        toast("YOUR CAR IS OUT", detail.c_str());
    }
    if (wait != 0 || state == 2) {
        if (kc_flashback(crash)) {
            kc_broken = false;
            kc_watch = 1;
            LOG("%s keep race: the crash is undone, your race goes on", tstamp().c_str());
            toast("CRASH UNDONE", "FLASHBACK: KEEP RACING");
            return;
        }
    }
    bool go = manual_on || active || (state == 0 && (wait == 0 || (wait > 0 && t - crash >= wait)));
    if (go) {
        kc_watch = 1;
        kc_since = t;
        if (wait != 0 || state == 2)
            LOG("%s keep race: watching starts (%s)", tstamp().c_str(), manual_on ? "your key" : active ? "already watching" : "the wait is over");
    }
}

void tick()
{
    {
        PerfScope p(3);
        learn_me();
    }
    if (kc_check_at && now() >= kc_check_at) {
        kc_check_at = 0;
        auto st = swofty::cars::live::Car(uint32_t(kc_check_car)).control();
        LOG("%s GARAGE CHECK: car %d 1.5 s after the garage call: %s, controller flags %#x (pit lane bit %d)", tstamp().c_str(), kc_check_car,
            st ? (st->mode == swofty::sessions::Control::human ? "human" : "AI") : "no controller", st ? st->flags : 0u, st ? int(st->flags & 1u) : -1);
    }
    {
        PerfScope p(9);
        cf_pump(g_player.load(), active, active && now() - act_started < 6.0 ? 3 : 1);
    }
    for (double &t : g_late_cleanup)
        if (t && now() >= t) {
            t = 0;
            if (!active)
                hud_cleanup("after the restart", false);
        }
    if (cam_kick_at && now() >= cam_kick_at) {
        cam_kick_at = 0;
        if (int vk = camera_vk()) {
            if (game_in_front())
                if (HANDLE t = CreateThread(nullptr, 0, camera_key_thread, reinterpret_cast<void *>(uintptr_t(vk)), 0, nullptr)) {
                    CloseHandle(t);
                    LOG("camera key %.*s pressed once after spectating", int(std::string_view(camera_key).size()), std::string_view(camera_key).data());
                }
        }
    }
    if (after_off_log && now() >= after_off_log) {
        after_off_log = 0;
        uint32_t m[2] = {0, 0};
        mem_read(hm_addr, m, 8);
        LOG("HUD masks 0.6 s after switching off: race-HUD %#x [%s] | spectator-HUD %#x [%s]", m[0], hm_text(m[0]).c_str(), m[1], hm_text(m[1]).c_str());
    }
    {
        // the session is over when your car no longer reports a controller: stop spectating and forget it
        PerfScope p(4);
        static double gone_next = 0;
        static bool gone_last = false;
        int me0 = g_player.load();
        (void)gone_next;
        gone_last = me0 >= 0 && me0 < 32 && g_cf[me0].t > 0 && !g_cf[me0].ok;   // your car is read about once a second (cf_pump)
        bool gone = me0 >= 0 && gone_last;
        if (!gone)
            kc_session_gone = 0;
        else if (kc_session_gone == 0)
            kc_session_gone = now();
        else if (now() - kc_session_gone > 3.0) {
            kc_session_gone = 0;
            LOG("session over (your car %d has no controller any more): spectate and state cleared", me0);
            spectate_off("session over");
            g_player = -1;
            kc_broken = false;
            kc_garaged = false;
            kc_parked = 0;
            kc_since = 0;
            sg_parked = false;
            kc_vehicle = -1;
            return;
        }
    }
    LARGE_INTEGER pt_garage = perf_now();
#if KIZI_PARK
    pk_tick();
#endif
    if (start_garage && sg_t0 > 0 && now() - sg_t0 >= 2.0 && !kc_garaged.load()) {
        // spectator mode: park your car in the garage from the start of the race (no crash needed) and spectate
        char how[160] = "";
        int found = sg_find_me(how, sizeof how);
        void *sys = kc_pit_system.load();
        if (found >= 0 && sys) {
            kc_vehicle = found;
            g_player = found;
            const char *w = sg_race.load() ? "start in the garage (spectator mode)" : "start in the garage, parked before the race (pre-race)";
            LOG("%s START IN GARAGE: your car is %d (%s)", tstamp().c_str(), found, how);
#if KIZI_PARK
            bool by_spot = park_where.get() == "pit";
            if (by_spot) {
                // Pit state 9 (in the garage) first, and held by the wrap: the game's auto-reset to track only watches cars on track
                // (pit state 1), so a parked car in this state is not teleported back to the track. Then the placement.
                kc_garage_car(found, "your car, then the safety car's spot");
                if (park_pit(found, w)) {
                    kc_garaged = true;
                    toast("CAR IN THE PIT LANE", "THE RACE GOES ON");
                } else {
                    LOG("%s START IN GARAGE: could not park at the safety car's spot, trying the garage call", tstamp().c_str());
                    by_spot = false;
                    kc_garage(w);
                }
            } else {
                kc_garage(w);
            }
#else
            const bool by_spot = false;
            kc_garage(w);
#endif
            if (kc_garaged.load()) {
                if (!by_spot)
                    kc_parked |= 1u << found;
                if (park_teammate) {
                    bool guessed = false;
                    int mate = sg_find_mate(found, &guessed);
                    if (mate >= 0) {
                        LOG("%s START IN GARAGE: your teammate is car %d (%s)", tstamp().c_str(), mate,
                            guessed ? "a guess: the other car of your pair, no team data" : "same team in the entrants list");
                        kc_garage_car(mate, "your teammate, start in the garage");
                    } else
                        LOG("%s START IN GARAGE: teammate not found (no team data, and car %d is not an AI car)", tstamp().c_str(), found ^ 1);
                }
                sg_parked = true;
                if (sg_race.load()) {
                    kc_watch = 1;       // no flashback wait for a garage start
                    kc_crash_t = now();
                    kc_broken = true;   // the race is on: spectating starts by itself, like after a crash
                    kc_since = now();
                }
                sg_t0 = 0;
            }
        } else if (now() - sg_t0 > 240.0) {
            LOG("START IN GARAGE: gave up after 240 s (%s; pit lane system %s)", how, sys ? "seen" : "not seen");
            sg_t0 = 0;
        } else if (now() - sg_t0 > 2.0 + sg_tries_log * 10.0) {
            sg_tries_log++;
            LOG("START IN GARAGE: waiting (%s; pit lane system %s)", how, sys ? "seen" : "not seen");
        }
    }
    perf_add(5, pt_garage);
    kc_crash_tick();
    {
        // the wreck goes to the garage only once watching has started: not while you may still use a flashback
        std::string_view ga = garage_after;
        double limit = ga == "3" ? 3 : ga == "6" ? 6 : ga == "10" ? 10 : 0;
        if (kc_broken.load() && kc_watch.load() == 1 && !kc_garaged.load() && limit > 0 && kc_since > 0 && now() - kc_since >= limit)
            kc_garage("the crash message was dropped earlier");
    }
    LARGE_INTEGER pt_ai = perf_now();
    bool ai = ai_driving();
    perf_add(6, pt_ai);
    bool out = kc_broken.load() && kc_watch.load() == 1;   // your car is out and watching may start (crash_watch)
    if (int rel = kc_release_car.exchange(-1); rel >= 0 && rel < 32) {
        void *sys = kc_pit_system.load();
        if (sys && swofty::game::Game_Pitlane_SetVehicleStatus.address()) {
            kc_own_call = true;
            uint64_t r = swofty::game::Game_Pitlane_SetVehicleStatus(sys, uint64_t(rel), 1);
            kc_own_call = false;
            LOG("%s GARAGE: restart: car %d given back from its garage (status 1) so the game hands it to you, call returned %llu", tstamp().c_str(),
                rel, (unsigned long long)r);
        } else {
            LOG("%s GARAGE: restart: car %d could not be given back (pit lane system not seen)", tstamp().c_str(), rel);
        }
    }
    if (!g_no_session.load())
        ret_tick();
    if (g_reset_req.exchange(false)) {
        bool was = active;
        ret_clear();
        spectate_off("race restart or new session");
        kc_broken = false;
            kc_garaged = false;
            kc_parked = 0;
            kc_since = 0;
        kc_vehicle = -1;
        manual_on = false;
        if (g_reset_new_session.exchange(false)) {
#if KIZI_PARK
            pk_hold_car = -1;   // a new session (maybe another track): the spot is looked up again. A restart keeps the pin.
#endif
            user_off = false;
        }   // only a new session clears it: pressing the key off stays off across restarts, even while AI Drive drives
        race_over = false;
        g_late_cleanup[0] = now() + 1.5;
        g_late_cleanup[1] = now() + 4.0;
        g_late_cleanup[2] = now() + 9.0;
        lost_since = 0;
        sg_tries_log = 0;
        LOG("reset: race (re)start or new session, spectating %s, all state cleared", was ? "switched off" : "was off");
        return;
    }
    bool no_sess = g_no_session.load();
    if (no_sess) {   // between sessions: forget the key's on state and any pending refresh
        manual_on = false;
        kc_broken = false;
        sc_bounce_at = 0;
        bounce_follow = -1;
    }
    bool td = !no_sess && td_out();
    bool want = !no_sess && !user_off && !race_over && (manual_on || out || td || (auto_on && ai));
    const char *reason = manual_on ? "key" : td ? "Terminal Damage: your car is out" : out ? "your car is out" : "AI Drive is driving";
    // your car is also known from the crash message we dropped for it
    if (g_player.load() < 0 && kc_vehicle.load() >= 0) {
        g_player = kc_vehicle.load();
        LOG("your car is vehicle %d (learnt from the crash message)", g_player.load());
    }
    if (want && !active)
        spectate_on(reason);
    else if (!want && active)
        spectate_off(manual_on ? "key" : "your car is racing again / AI Drive stopped");
    if (!active) {
        g_dir_paused = -1;
        g_view_car = -1;
        g_view_cam = 0;
        neg_first = pos_since = 0;
        if (bounce_follow >= 0 && now() > bounce_follow_at + 10.0)
            bounce_follow = -1;
        return;
    }
    PerfScope spectating(7);
    hm_watch();
    if (game_hud_on()) {   // keep the game's spectator HUD up
        hud_keep = true;
        hb_set(true);
        hm_fix();
    } else {               // a broadcast overlay draws instead: the game hides its own HUD as usual
        hud_keep = false;
        hb_set(false);
    }
    int me = g_player.load();
    auto view = swofty::spectator::current();
    int following = view ? int(view->following.index()) : -1;
    g_view_car = following;
    g_view_cam = view ? int(view->camera) : 0;
    bool pit = me >= 0 && cf(uint32_t(me)).ok && (cf(uint32_t(me)).flags & 1u) != 0;
    // Your car's CUTSCENE flag: the podium, the results or a cutscene. Stop for good (until the next race start) and leave the player's
    // race HUD hidden. The cool-down lap after the chequered flag does not set it, so it stays watchable.
    if (me >= 0) {
        int cb = cutscene_bit();
        if (cb >= 0 && cf(uint32_t(me)).ok && (cf(uint32_t(me)).flags >> cb & 1)) {
            race_over = true;
            lost_since = neg_first = 0;
            LOG("%s RACE OVER: your car has the CUTSCENE flag (flags %#x), spectating off, race HUD left hidden", tstamp().c_str(), cf(uint32_t(me)).flags);
            spectate_off("cutscene / podium", true);
            return;
        }
    }
    // 0.2.27: the camera is on a car that retired in the last 6 s: stay on it until 12 s after its retirement (or its garage). The game
    // moves its camera off a retired car by itself after about 2 s (2026-11-27 log: H on car 21, 2 s later car 12, no move of ours), so
    // that car is followed again, at most 3 times. The director and the auto-pick leave it alone meanwhile.
    static int rw_car = -1, rw_tries = 0;
    static double rw_until = 0, rw_next = 0;
    if (following >= 0 && following < 32 && following != me && following != rw_car) {
        double rt = g_ret_t[following].load();
        if (rt > 0 && now() - rt < 6.0 && !(g_ret_garaged.load() >> following & 1)) {
            rw_car = following, rw_tries = 0, rw_until = rt + 12.0, rw_next = 0;
            if (tvd_enabled())
                g_tvd.hold(rw_car, now(), rw_until - now());
            LOG("%s RETIRED CAR %d: watching it where it stopped for %.1f s", tstamp().c_str(), rw_car, rw_until - now());
        }
    }
    if (rw_car >= 0 && (now() >= rw_until || (g_ret_garaged.load() >> rw_car & 1) || g_ret_t[rw_car].load() == 0)) {
        LOG("%s RETIRED CAR %d: watching it ends (%s)", tstamp().c_str(), rw_car,
            g_ret_t[rw_car].load() == 0 ? "restart" : now() >= rw_until ? "time up" : "it went to its garage");
        rw_car = -1;
        if (tvd_enabled())
            g_tvd.resume();
    }
    if (rw_car >= 0 && following != rw_car && now() >= rw_next) {
        if (rw_tries >= 3) {
            LOG("%s RETIRED CAR %d: the camera left it again (now car %d): given up", tstamp().c_str(), rw_car, following);
            rw_car = -1;
            if (tvd_enabled())
                g_tvd.resume();
        } else {
            rw_tries++;
            rw_next = now() + 0.5;
            auto r = swofty::spectator::follow(swofty::cars::live::Car(uint32_t(rw_car)));
            LOG("%s RETIRED CAR %d: the camera moved to car %d, followed again (#%d) -> %s", tstamp().c_str(), rw_car, following, rw_tries,
                swofty::result_name(r));
            if (tvd_enabled())
                g_tvd.hold(rw_car, now(), rw_until - now());
            return;
        }
    }
    // the safety car came in: refresh the spectator HUD (see the comment at sc_seen)
    if (now() >= sc_next) {
        sc_next = now() + 1.0;
        bool any = false;
        for (uint32_t c = 0; c < 32 && !any; c++)
            any = is_safety_car(c);
        if (sc_seen && !any && sc_bounce_at == 0 && active) {
            sc_bounce_at = now() + 3.0;
            LOG("%s SAFETY CAR IN: the spectator HUD is refreshed in 3 s (off and on once)", tstamp().c_str());
        }
        sc_seen = any;
    }
    if (sc_bounce_at && !active)
        sc_bounce_at = 0;   // watching stopped meanwhile: nothing to refresh (it used to fire the moment you switched on again)
    if (sc_bounce_at && now() >= sc_bounce_at) {
        sc_bounce_at = 0;
        int st_t = g_session_type.load();
        if (!race_over && (st_t < 0 || st_t == 2 || st_t == 3)) {
            bounce_follow = following;
            bounce_follow_at = now() + 2.5;
            LOG("%s SAFETY CAR IN: spectating off, then on again (watching car %d)", tstamp().c_str(), following);
            spectate_off("safety car in: refreshing the HUD");
            return;
        }
    }
    if (bounce_follow >= 0 && now() >= bounce_follow_at) {
        if (bounce_follow != me && watchable(uint32_t(bounce_follow)) && following != bounce_follow) {
            auto r = swofty::spectator::follow(swofty::cars::live::Car(uint32_t(bounce_follow)));
            LOG("%s SAFETY CAR IN: follow car %d again -> %s", tstamp().c_str(), bounce_follow, swofty::result_name(r));
            if (tvd_enabled())
                g_tvd.note_follow(bounce_follow, now());
        }
        bounce_follow = -1;
    }
    // Fallback: the director follows nobody for 3 s (podium, results). The auto-pick below used to give it a new car every 2 s and
    // reset this timer, so also count the time since it FIRST had no target: if it has not followed a car steadily for 8 s since
    // then, and it is more than 12 s, the race is over.
    if (following < 0) {
        if (!neg_first)
            neg_first = now();
        pos_since = 0;
    } else {
        if (!pos_since)
            pos_since = now();
        if (now() - pos_since > 8.0)
            neg_first = 0;
    }
    bool stuck = neg_first && now() - neg_first > 12.0;
    // (in qualifying and practice the director may have no car to follow for a long time: that is not the end of a session)
    if (!g_tvd.non_race() && ((following < 0 && now() - act_started > 3.0) || stuck)) {
        if (lost_since == 0)
            lost_since = now();
        if (now() - lost_since > 3.0 || stuck) {
            race_over = true;
            lost_since = neg_first = 0;
            spectate_off("the director has no steady target: race over / cutscene", true);
            return;
        }
    } else {
        lost_since = 0;
    }
    // the TV director (Broadcast style): picks who to show from the UDP data. It only acts while a car is followed (or in the first
    // seconds after spectating started), so the end-of-race detection above still sees "nobody followed" at the podium.
    bool dir_moved = false;
    if (tvd_enabled()) {
        g_tvd.set_preset(std::string(dir_mode()));
        if (g_tvd_resume.exchange(false)) {
            g_tvd.resume();
            LOG("%s DIRECTOR: resumed from the web panel", tstamp().c_str());
        }
        g_dir_paused = int(std::ceil(g_tvd.paused_left(now())));
        for (const auto &l : g_tvd.take_logs())
            LOG("%s DIRECTOR %s", tstamp().c_str(), l.c_str());
        if (following >= 0 || now() - act_started < 6.0) {
            // In practice and qualifying the game keeps the "pit lane" controller flag on every AI car, also out on track (2026-11-26 log:
            // "0 showable", the director never cut): there the director's own UDP data (on track, flying lap) decides, not the flags.
            bool nr = g_tvd.non_race();
            auto pk = g_tvd.decide(now(), following, [&](int c) { return c != me && (nr ? !is_safety_car(uint32_t(c)) : watchable(uint32_t(c))); });
            if (pk.user_override)
                LOG("%s DIRECTOR %s", tstamp().c_str(), pk.why.c_str());
            if (pk.car >= 0 && pk.car < 32 && (g_ret_garaged.load() >> pk.car & 1) && g_ret_t[pk.car].load() > 0) {
                LOG("%s DIRECTOR -> car %d [%s] %s: skipped, the car is already in its garage", tstamp().c_str(), pk.car, tvd::kind_name(pk.kind),
                    pk.why.c_str());
                g_tvd.drop_shot();
            } else if (pk.car >= 0) {
                auto r = swofty::spectator::follow(swofty::cars::live::Car(uint32_t(pk.car)));
                LOG("%s DIRECTOR -> car %d [%s] %s (was %d): follow -> %s", tstamp().c_str(), pk.car, tvd::kind_name(pk.kind), pk.why.c_str(), following,
                    swofty::result_name(r));
                dir_moved = true;
            }
        }
    }
    // your own car is out or sits in the pit lane or garage: watch another car that is still racing
    // (the game's spectator keys can't leave it). Also move on when the followed car has retired.
    bool own_bad = following == me && (pit || out);
    // following -1 = the director has no target (your car vanished after the retire): pick a car too
    // only in a race (or when the session type is not known): in practice and qualifying cars in the pit lane are normal, and the camera
    // must stay where the viewer put it
    int stype = g_session_type.load();
    bool race_like = stype < 0 || stype == 2 || stype == 3;
    bool other_bad = race_like && now() - act_started > 3.0 && !(rw_car >= 0 && following == rw_car) && (following < 0 || (following != me && !car_racing(uint32_t(following)) && !is_safety_car(uint32_t(following))));
    if (leave_own_car && me >= 0 && (own_bad || other_bad) && now() - act_started > 1.0 && now() >= next_follow && !dir_moved) {
        next_follow = now() + (tries < 30 ? 2.0 : 10.0);
        tries++;
        int start = following >= 0 ? following : me;
        int target = -1;
        for (int i = 1; i < 32 && target < 0; i++) {
            int c = (start + i) % 32;
            if (c != me && watchable(uint32_t(c)))
                target = c;
        }
        if (target < 0) {
            LOG("AUTO-PICK #%d: no car is racing right now (followed car %d)", tries, following);
        } else {
            auto r = swofty::spectator::follow(swofty::cars::live::Car(uint32_t(target)));
            LOG("AUTO-PICK #%d: %s, follow(car %d) -> %s", tries, own_bad ? "your car is out/in the pits" : "followed car is out", target,
                swofty::result_name(r));
            if (tvd_enabled())
                g_tvd.note_follow(target, now());   // not the viewer's own camera change
        }
    }
    if (following != last_following || now() - last_log > 10.0) {
        last_log = now();
        last_following = following;
        LOG("%s STATE: following car %d (%s), camera %d, your car %d%s, AI Drive %d, manual %d, out %d", tstamp().c_str(),
            following, following == me ? "your car" : "another car", view ? int(view->camera) : -1, me, pit ? " (pit lane flag)" : "", ai ? 1 : 0,
            manual_on ? 1 : 0, out ? 1 : 0);
    }
    if (debug_log) {
        // one compact line whenever anything below changes (at most 6 a second) and every 5 s
        auto flags_of = [](int c, const char **mode) -> int64_t {
            *mode = "-";
            if (c < 0)
                return -1;
            const CarCf &s = cf(uint32_t(c));
            if (!s.ok)
                return -1;
            *mode = s.human ? "human" : "ai";
            return int64_t(s.flags);
        };
        const char *mm = "-", *fm = "-";
        int64_t mf = flags_of(me, &mm), ff = flags_of(following, &fm);
        uint32_t mk[2] = {0, 0};
        mem_read(hm_addr, mk, 8);
        char line[420];
        snprintf(line, sizeof line,
                 "follow %d cam %d | me %d %s flags %#llx | followed %s flags %#llx racing %d | out %d kc %d | masks %#x/%#x | hv calls %d forced %d last(%d,%d) | fixes %d picks %d",
                 following, view ? int(view->camera) : -1, me, mm, (unsigned long long)(mf < 0 ? 0 : mf), fm, (unsigned long long)(ff < 0 ? 0 : ff),
                 following >= 0 && car_racing(uint32_t(following)) ? 1 : 0, out ? 1 : 0, kc_broken.load() ? 1 : 0, mk[0], mk[1],
                 hv_calls.load(), hv_forced.load(), hv_last_following.load(), hv_last_visible.load(), hm_fixes, tries);
        static std::string last;
        static double last_t = 0, last_hb = 0;
        std::string cur = line;
        bool changed = cur != last;
        if ((changed && now() - last_t > 0.5) || now() - last_hb > 5.0) {
            last = cur;
            last_t = now();
            last_hb = now();
            LOG("%s SNAP %s", tstamp().c_str(), line);
        }
    }
}

// The spectate key's action (also the island's Spectate switch).
void toggle_spectate(const char *who)
{
    if (active || manual_on) {
        manual_on = false;
        user_off = true;
        spectate_off("key");
        if (kc_broken.load() && !kc_garaged.load())
            kc_watch = 2;   // after a crash: the wreck is not sent to the garage now, and a flashback still undoes the crash
    } else {
        manual_on = true;
        user_off = false;
        race_over = false;
    }
    LOG("%s: spectate %s", who, manual_on ? "ON" : "OFF (stays off until you press the key again or the race restarts)");
    toast(manual_on ? "SPECTATE ON" : "SPECTATE OFF", "WATCH THE WHOLE GRID");
}

void handle_key()
{
    static int vk = 0;
    static double vk_at = -10;
    if (now() - vk_at > 1.0) {   // the key setting is read once a second, not on every frame
        vk_at = now();
        vk = key_vk(hotkey);
    }
    bool down = vk && (GetAsyncKeyState(vk) & 0x8000) && game_in_front();
    if (down && !key_was_down)
        toggle_spectate("hotkey");
    key_was_down = down;
}

// Something to react to soon: spectating, a pending cleanup or a garage start, a crashed car, a restart, AI Drive driving. Otherwise the
// tick is nearly empty and runs twice a second instead of five times.
bool tick_busy()
{
    if (active || manual_on || kc_broken.load() || sg_t0 > 0 || g_reset_req.load() || cam_kick_at > 0 || after_off_log > 0 ||
        g_late_cleanup[0] > 0 || g_late_cleanup[1] > 0 || g_late_cleanup[2] > 0)
        return true;
#if KIZI_PARK
    if (pk_hold_car >= 0)
        return true;
#endif
    return ai_driving();
}

#include "broadcast_panel.hpp"
#include "racecontrol.hpp"
#include "flashback.hpp"
#include "island.hpp"

void frame(double, void *)
{
    PerfScope all(0);
    {
        PerfScope k(1);
        handle_key();
    }
    {
        PerfScope pb(8);
        bp_frame();
        isl_frame();
        fb_tick(kc_garaged.load() || sg_parked.load());
        rc_frame();
    }
    static double last_tick = 0;
    if (now() - last_tick < (tick_busy() ? 0.2 : 0.5))
        return;
    last_tick = now();
    {
        PerfScope t(2);
        tick();
    }
    perf_report();
}

}  // namespace

SWOFTY_ON_LOAD
{
    LOG("v" ADDON_VERSION " loading: auto %d, hotkey %.*s, leave own car %d", auto_on.get() ? 1 : 0, int(std::string_view(hotkey).size()),
        std::string_view(hotkey).data(), leave_own_car.get() ? 1 : 0);
    watch_player_events();
    if (HANDLE t = CreateThread(nullptr, 0, keep_main, nullptr, 0, nullptr))
        CloseHandle(t);
    if (HANDLE t = CreateThread(nullptr, 0, udp_main, nullptr, 0, nullptr))
        CloseHandle(t);
    if (HANDLE t = CreateThread(nullptr, 0, bp_main, nullptr, 0, nullptr))
        CloseHandle(t);
    if (HANDLE t = CreateThread(nullptr, 0, rc_main, nullptr, 0, nullptr))
        CloseHandle(t);
    if (HANDLE t = CreateThread(nullptr, 0, fb_find, nullptr, 0, nullptr))
        CloseHandle(t);
    lv_subscribe();
    if (HANDLE t = CreateThread(nullptr, 0, lv_main, nullptr, 0, nullptr))
        CloseHandle(t);
    if (ov::available()) {
        auto pr = ov::on_paint(isl_paint);
        LOG("island overlay: %s (overlay v2 %s, v3 input %s)", ov::name(pr), ov::v2() ? "yes" : "no", ov::v3() ? "yes" : "no");
    } else {
        LOG("island overlay: Swofty's overlay is not available (feature off or old launcher)");
    }
    if (keep_race)
        kc_find();
    hm_find();
    vm_find();
    // the spectator HUD is hidden by the game while the director follows another car: keep it up
    {
        auto r = swofty::events::on<swofty::spectator::events::HudVisible>().before(
            [](swofty::spectator::events::HudVisible &e, const swofty::events::Context &) {
                static int shown = 0;
                int calls = ++hv_calls;
                bool was = e.visible;
                hv_last_following = int(e.following.index());
                hv_last_visible = was ? 1 : 0;
                bool forced = hud_keep.load() && !e.visible;
                if (forced) {
                    e.visible = true;
                    hv_forced++;
                }
                if (debug_log && (shown++ < 60))
                    LOG("%s EVENT hud.spectator.visible #%d: following car %u, game says visible=%d -> %s", tstamp().c_str(), calls,
                        e.following.index(), was ? 1 : 0, forced ? "kept visible" : "left as it is");
            });
        LOG("event hud.spectator.visible: %s", swofty::events::name(r));
    }
    // a new session starts without the director
    {
        auto r = swofty::events::on("session.start").after([](std::span<const std::byte>, const swofty::events::Context &ctx) {
            note_player(ctx, "session.start");
            g_tvd.reset();
            g_dir_override = -1;   // the island's director choice was for the last session
            active = false;
            g_watching = false;
            hud_keep = false;
            tries = 0;
            kc_broken = false;
            kc_garaged = false;
            kc_parked = 0;
            kc_since = 0;
        });
        if (r != swofty::events::Result::ok)
            LOG("event session.start: %s", swofty::events::name(r));
    }
    auto r = swofty::events::on_frame(frame);
    if (r != swofty::events::Result::ok)
        LOG("frame callback %s: the addon can't run", swofty::events::name(r));
}

SWOFTY_WRAP(Ne_Post_BusMessage, uint64_t, void *bus, void *msg)
{
    uint64_t vt = 0;
    // Your car retires in a race (the pause menu's Retire, or Terminal Damage's retirement after 10 s standing still): the game ends a
    // single-player race when its last human retires (2026-11-21 log: "session end (NOT_IN_SESSION set)" right after the retirement).
    // With "keep the race going" the request (MessageVehicleStatusRequest {vtable, 0, u8 vehicle, u8 status, u8 reason, u8 apply},
    // status 7 = retired) is dropped for your car: you watch the rest and your car goes to its garage. Only in a race: in practice and
    // qualifying the same button ends the session, and that stays.
    if (keep_race && kc_status_vt && msg && mem_read(uintptr_t(msg), &vt, 8) && vt == kc_status_vt) {
        uint32_t packed = 0;
        mem_read(uintptr_t(msg) + 0x10, &packed, 4);
        int veh = int(packed & 0xff), status = int((packed >> 8) & 0xff), reason = int((packed >> 16) & 0xff);
        int st = g_session_type.load();
        bool race = st == 2 || st == 3 || (st < 0 && bs.type >= 15 && bs.type <= 17);
        if (status == 7 && race && !race_over && veh < 32) {
            bool mine = veh == g_player.load();
            if (!mine && g_player.load() < 0) {
                auto c = swofty::cars::live::Car(uint32_t(veh)).control();
                mine = c && c->mode == swofty::sessions::Control::human;
            }
            if (mine) {
                if (!kc_broken.load())
                    kc_crash_t = now();
                if (!kc_broken.load() || kc_watch.load() != 1) {
                    kc_watch = 1;   // you chose to retire: watching starts at once, the garage timer counts from now
                    kc_since = now();
                }
                kc_vehicle = veh;
                kc_broken = true;
                kc_retired_now = true;
                LOG("keep race: your car %d retired (status 7, reason %d): kept from ending the race, you watch and your car goes to its garage",
                    veh, reason);
                return 0;
            }
        }
    }
    if (keep_race && kc_term_vt && msg && mem_read(uintptr_t(msg), &vt, 8) && vt == kc_term_vt) {
        uint8_t veh = 0xff;
        mem_read(uintptr_t(msg) + 0x10, &veh, 1);
        bool mine = false;
        if (veh < 32) {
            auto st = swofty::cars::live::Car(uint32_t(veh)).control();
            mine = (st && st->mode == swofty::sessions::Control::human) || int(veh) == g_player.load();
        }
        // Terminal Damage loaded: it handles your crash (failure toast, limping, retire, garage), so the message goes on to it
        static HMODULE td = nullptr;
        static double td_look = -10;
        if (!td && now() - td_look > 5.0) {
            td_look = now();
            td = GetModuleHandleW(L"terminal_damage_probe.dll");
        }
        // test option: the game's own crash screen comes up (its flashback works there, as in the base game: with the message dropped
        // the game's damage monitor refuses a flashback for a terminally damaged car). A Retire on that screen posts status 7, which the
        // retirement check above keeps from ending the race (to be confirmed in game).
        if (mine && crash_screen && !td) {
            static double said = -100;
            if (now() - said > 10.0) {
                said = now();
                LOG("keep race: crash screen first (test option): the crash message of your car %d goes through, the game shows its crash screen", int(veh));
            }
            mine = false;
        }
        if (mine && td) {
            static bool said = false;
            if (!said) {
                said = true;
                LOG("keep race: Terminal Damage is loaded, the crash message of your car %d is left to it", int(veh));
            }
            mine = false;
        }
        if (mine) {
            kc_vehicle = int(veh);
            if (!kc_broken.load()) {
                kc_watch = 0;   // the crash tick decides when watching starts (crash_watch)
                kc_crash_t = now();
            }
            if (!kc_broken.exchange(true))
                LOG("keep race: terminal damage message dropped for your car %d: the race goes on", int(veh));
            return 0;
        }
    }
    return orig(bus, msg);
}

// Race control: the safety car / VSC conditions' updates; while a call's window is open our condition passes (racecontrol.hpp).
SWOFTY_WRAP(Sess_ScCond_HazardDetected_Update, void, void *self)
{
    orig(self);
    rc_force_passed(0, self);
}

SWOFTY_WRAP(Sess_ScCond_TriggerVsc_Update, void, void *self)
{
    orig(self);
    rc_force_passed(1, self);
}

SWOFTY_WRAP(Game_Pitlane_SetVehicleStatus, uint64_t, void *sys, uint64_t vehicle, uint64_t status)
{
    kc_pit_system = sys;
    // diagnostics (the garage call stopped working after the game update of 2026-11-16): the game's own calls, so the status number
    // it uses for the garage on this build shows in the log. The first 60 calls, every call for your car, every status 9.
    {
        static int logged = 0;
        if (logged < 400 && (logged < 60 || status == 9 || int(vehicle) == g_player.load() || int(vehicle) == kc_check_car)) {
            logged++;
            LOG("%s PIT CALL %s: vehicle %llu status %llu", tstamp().c_str(), kc_own_call ? "(ours)" : "(game)", (unsigned long long)vehicle,
                (unsigned long long)status);
        }
    }
    // 0.2.27: a retired AI car stays where it stopped for retired_stay seconds (from its retirement); the tick sends it to the garage then
    if (!kc_own_call && status == 9 && vehicle < 32 && int(vehicle) != g_player.load() && !g_reset_req.load()) {
        double rt = g_ret_t[vehicle].load(), stay = ret_stay_s();
        if (rt > 0 && stay > 0 && now() - rt < stay) {
            std::lock_guard<std::mutex> g(g_ret_mu);
            if (g_ret_hold[vehicle].due == 0) {
                g_ret_hold[vehicle] = {sys, rt + stay};
                LOG("%s RETIRED CAR %d: the game's garage call (%.1f s after it retired) held back, it goes in %.1f s", tstamp().c_str(), int(vehicle),
                    now() - rt, rt + stay - now());
            }
            return 0;
        }
    }
    if (status == 9 && vehicle < 32)
        g_ret_garaged.fetch_or(1u << vehicle);
    // a wreck that was sent to the garage stays there: the box-stop logic would otherwise release it again
    if (!kc_own_call && status != 9 && vehicle < 32 && !g_reset_req.load() &&
        ((kc_garaged.load() && int(vehicle) == kc_vehicle.load()) || (kc_parked.load() >> vehicle & 1)))
        return 0;
    return orig(sys, vehicle, status);
}

SWOFTY_ADDON()
