// SPDX-License-Identifier: MIT
// The live feed: Swofty's live state (read from the game's memory, and from the game's UDP packets inside the game, without a
// port) instead of this addon's own UDP socket. Ten times a second it builds the same packets the game's UDP telemetry sends
// (format 2026, 24 car slots: participants, lap data, car telemetry, car status, car damage, session) from the live state, and an
// event packet for each event (Swofty's telemetry.overtake / collision / retirement and session.penalty events, and lights out,
// the chequered flag, the red flag, the safety car and the fastest lap from the session state), and hands them to udp_handle,
// the code that reads the real packets. So the island, the camera director and the web panel work unchanged. A car's slot is
// its vehicle id (the id the spectator calls use). While the feed runs, the UDP socket stays closed; with "pass UDP to another
// program" on, the socket is used as before (that option needs it).
// Included by spectator_hud.cpp after udp_main (uses udp_handle, LOG, now, the settings).

#include "kz_live.h"

const KzLive *lv_table()
{
    static const KzLive *t = nullptr;
    static double look = -10;
    if (t || now() - look < 5.0)
        return t;
    look = now();
    HMODULE core = GetModuleHandleW(L"swofty_core.dll");
    auto get = core ? reinterpret_cast<KzCoreLiveFn>(reinterpret_cast<void *>(GetProcAddress(core, "SwoftyCoreLive"))) : nullptr;
    const KzLive *got = get ? get() : nullptr;
    if (got && got->version < 6)   // car_detail (lap times, driver status, grid) needs table version 6
        got = nullptr;
    t = got;
    return t;
}

// events from Swofty (flow thread) -> event packets, sent by the feed thread
std::mutex lv_ev_mu;
std::vector<std::array<uint8_t, 44>> lv_ev;

void lv_push_event(const char *code, int a, int b, int c = 255, int d = 255, const float *f = nullptr, int sec = 255)
{
    std::array<uint8_t, 44> p{};
    p[0] = 2026 & 0xff, p[1] = 2026 >> 8, p[2] = 25, p[6] = 3;
    memcpy(&p[29], code, 4);
    p[33] = uint8_t(a), p[34] = uint8_t(b), p[35] = uint8_t(c), p[36] = uint8_t(d);
    p[37] = uint8_t(sec);
    if (f)
        memcpy(&p[34], f, 4);
    std::lock_guard<std::mutex> g(lv_ev_mu);
    if (lv_ev.size() < 64)
        lv_ev.push_back(p);
}

void lv_on_overtake(const SwoftyEvent *e, void *) { lv_push_event("OVTK", int(e->a), int(e->b)); }
void lv_on_collision(const SwoftyEvent *e, void *) { lv_push_event("COLL", int(e->a), int(e->b)); }
void lv_on_retirement(const SwoftyEvent *e, void *) { lv_push_event("RTMT", int(e->a), 255); }

void lv_subscribe()
{
    swofty::events::subscribe("telemetry.overtake", lv_on_overtake);
    swofty::events::subscribe("telemetry.collision", lv_on_collision);
    swofty::events::subscribe("telemetry.retirement", lv_on_retirement);
    // session.penalty {size, version, u32 car, u32 other car, u8 type, u8 infringement, u8 seconds, u8 places, i32 lap}: as the
    // game's PENA packet {type, infringement, car, other car, time}
    auto r = swofty::events::on("session.penalty").after([](std::span<const std::byte> pl, const swofty::events::Context &) {
        if (pl.size() < 20)
            return;
        const uint8_t *p = reinterpret_cast<const uint8_t *>(pl.data());
        uint32_t car = 0, other = 0;
        memcpy(&car, p + 8, 4);
        memcpy(&other, p + 12, 4);
        lv_push_event("PENA", p[16], p[17], int(car), int(other), nullptr, p[18]);
    });
    LOG("live feed: Swofty events subscribed (session.penalty %s)", swofty::events::name(r));
}

void lv_u16(uint8_t *p, uint32_t v) { p[0] = uint8_t(v), p[1] = uint8_t(v >> 8); }
void lv_ms(uint8_t *p, uint32_t ms)   // u16 milliseconds part + u8 minutes, as the lap data's times
{
    lv_u16(p, ms % 60000), p[2] = uint8_t(std::min<uint32_t>(ms / 60000, 255));
}

DWORD WINAPI lv_main(void *)
{
    static uint8_t lap[29 + 24 * 57 + 2], tel[29 + 24 * 59 + 4], sta[29 + 24 * 59], dmg[29 + 24 * 46], ses[29 + 640], par[30 + 24 * 60];
    int last_lights = -1, last_chq = 0, last_red = 0, last_sc = 0, last_phase = -1;
    uint32_t last_fl = 0;
    double next_slow = 0;
    bool said = false;
    for (;;) {
        Sleep(100);
        bool need = (start_garage && park_teammate) || tvd_enabled() || panel_on() || island_needs_udp();
        std::string_view fw = udp_forward;
        const KzLive *t = need && fw == "off" ? lv_table() : nullptr;
        KzLiveSession s{};
        s.version = KZ_LIVE_VERSION, s.size = sizeof s;
        if (!t || !t->available || !t->available() || !t->session || t->session(&s) != 0 || !(s.have & KZ_LIVE_SHAVE_CARS)) {
            if (g_live_on.exchange(false))
                LOG("live feed: off (%s)", !need ? "nothing needs it" : fw != "off" ? "UDP forwarding needs the socket" : "no live state: the UDP socket is used");
            continue;
        }
        if (!g_live_on.exchange(true) || !said) {
            said = true;
            LOG("live feed: on - Swofty's live state (table v%u) instead of the UDP socket", t->version);
        }
        auto head = [&](uint8_t *p, uint8_t id) {
            p[0] = 2026 & 0xff, p[1] = 2026 >> 8, p[2] = 25, p[6] = id;
            p[27] = s.player >= 0 && s.player < 24 ? uint8_t(s.player) : 255;
        };
        memset(lap, 0, sizeof lap), memset(tel, 0, sizeof tel), memset(sta, 0, sizeof sta), memset(dmg, 0, sizeof dmg);
        head(lap, 2), head(tel, 6), head(sta, 7), head(dmg, 10);
        bool slow = now() >= next_slow;   // participants and session twice a second
        if (slow) {
            next_slow = now() + 0.5;
            memset(par, 0, sizeof par);
            head(par, 4);
        }
        int count = 0;
        for (uint32_t v = 0; v < 24; v++) {
            KzLiveCar c{};
            c.version = KZ_LIVE_VERSION, c.size = sizeof c;
            if (!t->car || t->car(v, &c) != 0)
                continue;
            count = int(v) + 1;
            KzLiveCarDetail d{};
            d.version = KZ_LIVE_VERSION, d.size = sizeof d;
            bool hd = t->car_detail && t->car_detail(v, &d) == 0;
            uint8_t *e = lap + 29 + v * 57;
            bool times = hd && (d.have & KZ_LIVE_HAVE_LAP_TIMES);
            if (times) {
                memcpy(e, &d.last_lap_ms, 4);
                memcpy(e + 4, &d.current_lap_ms, 4);
                lv_ms(e + 8, d.current_sector_ms[0]);
                lv_ms(e + 11, d.current_sector_ms[1]);
            }
            if (c.gap_ahead_ms != KZ_LIVE_NO_GAP && c.gap_ahead_ms > 0)
                lv_ms(e + 14, uint32_t(c.gap_ahead_ms));
            if (c.gap_leader_ms != KZ_LIVE_NO_GAP && c.gap_leader_ms > 0)
                lv_ms(e + 17, uint32_t(c.gap_leader_ms));
            memcpy(e + 20, &c.lap_m, 4);
            memcpy(e + 24, &c.total_m, 4);
            e[32] = uint8_t(std::max(0, std::min(c.position, 255)));
            e[33] = uint8_t(std::max(0, std::min(c.lap, 255)));
            e[34] = c.pit_status;
            e[35] = c.pit_stops;
            e[36] = c.sector;
            e[37] = times && !(d.lap_flags & KZ_LIVE_LAP_CURRENT_VALID) ? 1 : 0;
            e[43] = hd ? d.grid_position : 0;
            e[44] = hd && (d.have & KZ_LIVE_HAVE_DRIVER_STATUS) ? d.driver_status : 4;
            e[45] = c.result_status ? c.result_status : 2;
            uint8_t *m = tel + 29 + v * 59;
            lv_u16(m, uint32_t(std::max(0.0f, c.speed * 3.6f)));
            memcpy(m + 2, &c.throttle, 4);
            memcpy(m + 6, &c.steer, 4);
            memcpy(m + 10, &c.brake, 4);
            m[15] = uint8_t(int8_t(c.gear));
            lv_u16(m + 16, uint32_t(std::max(0.0f, c.rpm)));
            sta[29 + v * 59 + 26] = c.tyre_visual;
            if (hd && (d.have & KZ_LIVE_HAVE_TYRE_WEAR))
                memcpy(dmg + 29 + v * 46, d.tyre_wear, 16);
            if (slow) {
                uint8_t *q = par + 30 + v * 60;
                q[0] = (c.flags & KZ_LIVE_CAR_PLAYER) ? 0 : 1;   // AI controlled
                uint8_t team = hd ? uint8_t(d.team_id & 0xff) : 0;
                q[3] = team == 255 ? 254 : team;
                char name[128] = {};
                if (t->driver_name && t->driver_name(v, name, sizeof name) == 0)
                    memcpy(q + 10, name, std::min<size_t>(strlen(name), 31));
            }
        }
        if (slow) {
            par[29] = uint8_t(count);
            udp_handle(par, int(sizeof par));
            memset(ses, 0, sizeof ses);
            head(ses, 1);
            uint8_t *p = ses + 29;
            p[3] = uint8_t(std::min<uint32_t>(s.total_laps, 255));
            lv_u16(p + 4, uint32_t(std::max(0.0f, s.track_length_m)));
            p[6] = uint8_t(s.type);
            lv_u16(p + 9, uint32_t(std::max(0.0f, s.time_left_s)));
            p[14] = (s.hud_hidden_by & KZ_LIVE_HUD_PAUSED) ? 1 : 0;
            p[18] = 3;   // three marshal sectors, yellow from the session's yellow sectors
            for (int k = 0; k < 3; k++) {
                float st = k / 3.0f;
                memcpy(p + 19 + 5 * k, &st, 4);
                p[19 + 5 * k + 4] = (s.yellow_sectors >> k & 1) ? 3 : 1;
            }
            p[124] = s.safety_car == 0xff ? 0 : s.safety_car;
            udp_handle(ses, int(sizeof ses));
        }
        udp_handle(lap, int(sizeof lap));
        udp_handle(tel, int(sizeof tel));
        udp_handle(sta, int(sizeof sta));
        udp_handle(dmg, int(sizeof dmg));
        // events from the session state: lights out, chequered flag, red flag, safety car, fastest lap
        if (s.have & KZ_LIVE_SHAVE_START_LIGHTS) {
            if (last_lights > 0 && s.start_lights == 0)
                lv_push_event("LGOT", 0, 0);
            last_lights = s.start_lights;
        }
        if (s.chequered && !last_chq)
            lv_push_event("CHQF", 0, 0);
        last_chq = s.chequered;
        if ((s.have & KZ_LIVE_SHAVE_RED_FLAG) && s.red_flag && !last_red)
            lv_push_event("RDFL", 0, 0);
        last_red = s.red_flag;
        int sc = s.safety_car == 0xff ? last_sc : s.safety_car;
        int phase = (s.have & KZ_LIVE_SHAVE_SAFETY_CAR_PHASE) ? s.safety_car_phase : -1;
        if ((sc == 1 || sc == 2) && last_sc != sc)
            lv_push_event("SCAR", sc, 0);                                    // deployed
        else if (last_sc == 1 && phase == KZ_LIVE_SC_RETURNING && last_phase != phase)
            lv_push_event("SCAR", 1, 1);                                     // in this lap
        else if ((last_sc == 1 || last_sc == 2) && sc == 0)
            lv_push_event("SCAR", last_sc, 2);                               // in
        last_sc = sc, last_phase = phase;
        if ((s.have & KZ_LIVE_SHAVE_FASTEST_LAP) && s.fastest_lap_ms && s.fastest_lap_ms != last_fl) {
            if (last_fl && s.fastest_lap_ms < last_fl) {
                float f = s.fastest_lap_ms / 1000.0f;
                lv_push_event("FTLP", s.fastest_lap_vehicle, 0, 255, 255, &f);
            }
            last_fl = s.fastest_lap_ms;
        }
        std::vector<std::array<uint8_t, 44>> evs;
        {
            std::lock_guard<std::mutex> g(lv_ev_mu);
            evs.swap(lv_ev);
        }
        for (auto &p : evs) {
            p[27] = s.player >= 0 && s.player < 24 ? uint8_t(s.player) : 255;
            udp_handle(p.data(), int(p.size()));
        }
    }
}
