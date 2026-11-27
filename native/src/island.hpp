// SPDX-License-Identifier: MIT
// The island: a pill at the top centre of the screen (Swofty overlay) with the race state, that grows for a moment when something
// happens (overtake, contact, retirement, fastest lap, safety car / VSC / red flag, penalty, lights out, chequered flag) and opens a
// small menu when clicked: spectate on/off, the camera director's mode, the camera type, the previous / next car, and race control
// (safety car, VSC, red flag). Included by spectator_hud.cpp after broadcast_panel.hpp and racecontrol.hpp (uses the UDP data bu/bs/be
// of the web panel, g_view_car / g_view_cam, g_dir_paused, rc_request / rc_msg).
//
// Threads: isl_frame() runs on the game's frame (it reads the data, turns new events into island events, runs the menu's commands);
// isl_paint() runs on the render thread and only reads the snapshot under isl_mu and writes the command atomics.
// Input: an addon only gets mouse clicks while it holds overlay focus. The island takes focus while the cursor is over it (the core
// then draws a cursor and keeps the clicks from the game) and gives it back when the cursor leaves and the menu is closed.
// (deque and the overlay headers are included at the top of spectator_hud.cpp, outside the namespace)

namespace ov = swofty::overlay;

struct IslSnap {
    bool live = false;          // a session with data (UDP fresh) or spectating
    bool udp = false;
    bool race = false, paused = false;
    int lap = 0, laps = 0;
    int stype = 0, left = 0;    // the session type (UDP numbering) and its seconds left
    int flag = 0;               // 0 green, 1 yellow, 2 safety car, 3 VSC, 4 red, 5 formation
    std::string watched;        // "P3 NORRIS"
    bool spectating = false;
    int dir_mode = 0;           // 0 off, 1 broadcast, 2 top 10, 3 every action
    int dir_paused = -1;        // seconds left of the pause after a manual change, -1 = not paused
    int cam = 0;                // 1 TV pod, 2 broadcast
};
struct IslEvent {
    std::string title, sub;
    uint32_t color;
    int car = -1;               // the car the news key jumps to (-1 = none)
    int prio = 2;               // 1 small (an ordinary pass), 2 news, 3 big (new leader, flags, start, finish, race control)
    double qt = 0;              // when it was queued (small news that waited too long is dropped)
};

std::mutex isl_mu;
IslSnap isl_snap;
std::deque<IslEvent> isl_events;
std::atomic<int> isl_cmd_spectate{0}, isl_cmd_dir{-1}, isl_cmd_cam{0}, isl_cmd_step{0};
std::atomic<bool> isl_red{false};
double isl_red_t = 0;                     // when the red flag came (game thread)
std::atomic<int> isl_cmd_key{0};          // the island key was pressed (the painter opens / closes the menu)
std::atomic<bool> isl_hidden{false};      // hidden with the menu's Hide button; the key shows it again
std::atomic<int> isl_news_car{-1};        // the car of the news on screen (set by the painter), for the news key
std::atomic<double> isl_news_until{0};    // the news key still works until then (a moment after the news has gone)
std::atomic<int> isl_news_vk{0};          // the news key's virtual key, for the hint on the island (0 = no key)

// The island's style: the full bar at the top, or minimal = only the news, as a card at the bottom left (the free space between the
// timing tower and the speed dial of Swofty's F1 Broadcast Overlay). Auto = minimal while F1 Broadcast Overlay is loaded.
bool isl_minimal()
{
    std::string_view m = island_style;
    if (m == "full")
        return false;
    if (m == "minimal")
        return true;
    static double next = 0;
    static bool fbo = false;
    double t = double(GetTickCount64()) / 1000.0;
    if (t >= next) {
        next = t + 5.0;
        fbo = GetModuleHandleW(L"f1_broadcast_overlay.dll") != nullptr;
    }
    return fbo;
}

bool island_on()
{
    std::string_view m = island;
    return m == "on" || m == "spectate" || m == "always" || m == "reduced";
}

// The island needs the UDP feed only while it can show: in "only while spectating" (the default) only while you watch, so the port is not
// taken all the time for nothing (another telemetry tool may want it).
bool island_needs_udp()
{
    if (!island_on())
        return false;
    std::string_view m = island;
    return (m != "on" && m != "spectate") || g_watching.load();
}

// The queue holds the news on screen (front) and at most 3 waiting. When it is full, the smallest waiting item makes way for a bigger
// one; a new item that is not bigger than anything waiting is dropped. A big item goes before the small ones waiting.
void isl_push(const std::string &title, const std::string &sub, uint32_t color, int car = -1, int prio = 2)
{
    if (car == g_player.load())
        car = -1;                // your own car (parked or out) is not a car to jump to
    std::lock_guard<std::mutex> g(isl_mu);
    IslEvent e{title, sub, color, car, prio, now()};
    if (isl_events.size() >= 4) {
        size_t low = 1;
        for (size_t i = 2; i < isl_events.size(); i++)
            if (isl_events[i].prio < isl_events[low].prio)
                low = i;
        if (isl_events[low].prio >= prio) {
            LOG("island news dropped (queue full): %s %s", title.c_str(), sub.c_str());
            return;
        }
        LOG("island news dropped (made way): %s %s", isl_events[low].title.c_str(), isl_events[low].sub.c_str());
        isl_events.erase(isl_events.begin() + long(low));
    }
    size_t at = isl_events.size();
    while (at > 1 && isl_events[at - 1].prio < prio)
        at--;
    isl_events.insert(isl_events.begin() + long(at), e);
}

std::string isl_name(int i)
{
    if (i < 0 || i >= 24)
        return "Car " + std::to_string(i);
    std::string n = bu[i].name;   // bu_mu held by the caller
    if (n.empty()) {               // the UDP participants packet (every 5 s) has not come yet: Swofty's telemetry may know the name
        swofty::telemetry::Participant pp{};
        if (swofty::telemetry::participant(uint32_t(i), &pp) == swofty::telemetry::Result::ok)
            n.assign(pp.name, strnlen(pp.name, sizeof pp.name));
    }
    if (n.empty())
        n = "Car " + std::to_string(i);
    for (auto &c : n)
        c = char(std::toupper(uint8_t(c)));
    return n;
}

// A pass 2.5 s after the game reported it (bu_mu held). Shown when it sticks and matters:
//   NEW LEADER (for P1), PODIUM FIGHT (P2, P3), INTO THE POINTS (P10), FIGHTS BACK (retakes a place lost in the last 40 s),
//   ON THE MOVE (a car's 3rd pass in 2 minutes), the watched car's passes; an ordinary top-10 pass only every 15 s, not on lap 1.
// The same pair is shown once a minute (cars swapping back and forth on the straights), and a pass taken straight back is not shown.
std::map<int, double> isl_pass_news;   // min*32+max of a pair: when its pass was news (no CONTACT for the same moment right after)

void isl_pass(int a, int b, double t_pass, double t)
{
    static std::map<int, double> lost;           // a*32+b: when b took the place from a (for FIGHTS BACK)
    static std::map<int, double> pair_news;      // min*32+max: the last news of this pair
    static std::vector<std::pair<int, double>> gains;   // (car, time) of the passes that stuck
    static double last_small = -100;
    const BpU &A = bu[a], &B = bu[b];
    if (!A.name[0] || A.res != 2 || A.pos == 0 || B.pos == 0 || A.pos > B.pos || B.pit != 0 || b == g_player.load())   // not a parked car
        return;
    // the passed car is right behind now: at a restart the game sent a burst of passes and the island showed "NEW LEADER X TAKES
    // THE LEAD FROM" seven different cars (2026-11-27 log, 70 dropped from the full queue)
    if (B.pos != A.pos + 1)
        return;                                  // gone, or the place was taken straight back
    int pos = A.pos, wc = g_view_car.load(), pk = std::min(a, b) * 32 + std::max(a, b);
    bool watched = a == wc || b == wc;
    bool fightback = lost.count(b * 32 + a) && t_pass - lost[b * 32 + a] < 40.0;
    lost[a * 32 + b] = t_pass;
    gains.push_back({a, t_pass});
    int n = 0;
    for (auto it = gains.begin(); it != gains.end();) {
        if (t - it->second > 120.0) {
            it = gains.erase(it);
            continue;
        }
        n += it->first == a;
        ++it;
    }
    std::string an = isl_name(a), bn = isl_name(b), p = "P" + std::to_string(pos);
    std::string title, sub = an + " PASSES " + bn + " FOR " + p;
    int prio = 1;
    if (pos == 1)
        title = "NEW LEADER", sub = an + " TAKES THE LEAD FROM " + bn, prio = 3;
    else if (fightback && pos <= 10)
        title = "FIGHTS BACK", sub = an + " RETAKES " + p + " FROM " + bn, prio = 2;
    else if (n >= 3 && pos <= 15)
        title = "ON THE MOVE", sub = an + " UP TO " + p + ", " + std::to_string(n) + " PASSES IN 2 MIN", prio = 2;
    else if (pos <= 3)
        title = "PODIUM FIGHT", prio = 2;
    else if (pos == 10)
        title = "INTO THE POINTS", prio = 2;
    else if (watched)
        title = "OVERTAKE", prio = 2;
    else if (pos <= 10 && A.lap > 1 && t - last_small >= 15.0)
        title = "OVERTAKE", prio = 1;
    else
        return;
    if (prio < 3 && t - pair_news[pk] < 60.0)
        return;
    if (title == "ON THE MOVE")
        for (auto &g : gains)
            if (g.first == a)
                g.second = -1000;                // counted: the next ON THE MOVE needs 3 new passes
    pair_news[pk] = t;
    isl_pass_news[pk] = t;
    if (prio == 1)
        last_small = t;
    isl_push(title, sub, prio == 3 ? 0xf2c230ff : 0x2fbf71ff, a, prio);
}

// ---- incidents and race stories (bu_mu held, every 0.1 s) -------------------------------------------------------------------
// A collision is judged 2 s later by what it did (CRASH: a car lost most of its speed or 3+ places; else light CONTACT with its limits).
// A car on track that drops from racing speed to a crawl without a collision is a SPIN (moving again 2.5 s later) or STOPPED ON TRACK.
// 3+ cars in collisions within 3 s are one MULTI-CAR INCIDENT. Teammates and the leader get their own titles. Plus pit stops with
// the tyre change (top 10 or the watched car), comeback drives, closing in / overtake range (top 5 or 10, island_close), 5 laps to go
// and the last lap. Nothing runs behind the safety car, the VSC or a red flag except the pit stops.
struct IslColl {
    int a, b;
    double t;
    uint16_t ka, kb;
    uint8_t pa, pb;
};
std::vector<IslColl> isl_colls;             // collisions waiting to be judged
std::vector<IslColl> isl_coll_hist;         // the last seconds of collisions (multi-car incidents)
double isl_incident_t[24] = {};             // a car's last crash / spin / multi-car news
double isl_lights_t = 0;                    // lights out
int isl_gen = 0;                            // +1 at every lights out: the per-race state starts again

bool isl_neutral() { return isl_red || bs.sc == 1 || bs.sc == 2; }

const char *isl_tyre(uint8_t c)
{
    return c == 16 ? "SOFT" : c == 17 ? "MEDIUM" : c == 18 ? "HARD" : c == 7 ? "INTER" : c == 8 ? "WET" : "";
}

std::string isl_s(double s)
{
    char b[16];
    snprintf(b, sizeof b, "%.1f S", s);
    return b;
}

std::string isl_laptime(float s)
{
    char b[24];
    int m = int(s / 60.0f);
    snprintf(b, sizeof b, "%d:%06.3f", m, s - 60.0f * float(m));
    return b;
}

const char *isl_infringement(int i)
{
    switch (i) {
    case 0: case 1: return "BLOCKING";
    case 3: case 4: case 35: return "COLLISION";
    case 5: case 6: return "NOT GIVING THE PLACE BACK";
    case 7: case 8: case 9: case 27: case 28: case 29: case 52: return "TRACK LIMITS";
    case 11: return "IGNORING BLUE FLAGS";
    case 12: return "IGNORING YELLOW FLAGS";
    case 17: return "PIT LANE SPEEDING";
    case 19: case 23: case 24: return "TYRE RULES";
    case 34: return "JUMP START";
    case 36: case 37: case 38: case 43: return "SAFETY CAR RULES";
    case 45: case 46: return "PENALTY NOT SERVED";
    default: return "";
    }
}

// a new collision from the game's event: kept for judging; 3+ cars within 3 s = one multi-car incident at once
void isl_coll(int a, int b, double t)
{
    if (a >= 24 || b >= 24)
        return;
    isl_colls.push_back({a, b, t, bu[a].kmh, bu[b].kmh, bu[a].pos, bu[b].pos});
    isl_coll_hist.push_back({a, b, t, 0, 0, 0, 0});
    while (!isl_coll_hist.empty() && t - isl_coll_hist.front().t > 3.0)
        isl_coll_hist.erase(isl_coll_hist.begin());
    static double multi_t = -100;
    std::vector<int> cars;
    for (const auto &c : isl_coll_hist)
        for (int x : {c.a, c.b})
            if (std::find(cars.begin(), cars.end(), x) == cars.end())
                cars.push_back(x);
    if (cars.size() >= 3 && t - multi_t > 10.0 && !isl_neutral()) {
        multi_t = t;
        std::string who;
        for (size_t k = 0; k < cars.size() && k < 4; k++)
            who += (k ? (k + 1 == std::min<size_t>(cars.size(), 4) ? " AND " : ", ") : "") + isl_name(cars[k]);
        int best = cars[0];
        for (int x : cars) {
            isl_incident_t[x] = t;
            if (bu[x].pos && (!bu[best].pos || bu[x].pos < bu[best].pos))
                best = x;
        }
        isl_push("MULTI-CAR INCIDENT", who, 0xe10600ff, best, 3);
    }
}

void isl_story(double t, int wc)
{
    struct Car {
        double fast_t = 0, judge_t = 0, coll_t = -100, pit_t = 0, stop_seen = -100;
        int pos_fast = 0, pit_prev = 0, cmp_in = 0, pos_in = 0, comeback = 0, last_lap = -1, front = -1, ns = 0, close_lap = 0,
            range_lap = 0;
        uint32_t g[3] = {};
        bool armed = true;
    };
    static Car cs[24];
    static int gen = -1, told5 = 0, told_last = 0;
    static int coll_last = 0;
    static std::map<int, double> coll_pair;
    static double last_contact = -100;
    if (gen != isl_gen) {   // a new race (lights out): start again
        gen = isl_gen;
        for (auto &c : cs)
            c = Car{};
        told5 = told_last = 0;
        coll_pair.clear();
    }
    bool race = bs.type >= 15 && bs.type <= 17;
    bool live = race && isl_lights_t > 0 && t - isl_lights_t > 15.0 && !isl_neutral() && !bs.paused;
    int me = g_player.load();
    auto by_pos = [&](int p) {
        for (int i = 0; i < 24; i++)
            if (bu[i].name[0] && bu[i].pos == p)
                return i;
        return -1;
    };
    // collisions, 2 s later
    for (size_t k = 0; k < isl_colls.size();) {
        IslColl c = isl_colls[k];
        if (t - c.t < 2.0) {
            k++;
            continue;
        }
        isl_colls.erase(isl_colls.begin() + long(k));
        cs[c.a].coll_t = cs[c.b].coll_t = c.t;
        if (t - isl_incident_t[c.a] < 6.0 || t - isl_incident_t[c.b] < 6.0)
            continue;   // already told (multi-car incident)
        auto hurt = [&](int x, uint16_t k0, uint8_t p0) {
            if (bu[x].res != 2 || bu[x].pit)
                return 0;
            if (k0 >= 80 && (bu[x].kmh * 100 < k0 * 45 || bu[x].kmh < 30))
                return 2;
            return p0 && bu[x].pos >= p0 + 3 ? 1 : 0;
        };
        int ha = hurt(c.a, c.ka, c.pa), hb = hurt(c.b, c.kb, c.pb);
        bool mates = bu[c.a].team == bu[c.b].team && bu[c.a].team != 255;
        bool leader = c.pa == 1 || c.pb == 1;
        if ((ha || hb) && !isl_neutral()) {
            int x = hb > ha ? c.b : c.a;
            uint8_t p0 = x == c.a ? c.pa : c.pb;
            isl_incident_t[c.a] = isl_incident_t[c.b] = t;
            std::string sub = isl_name(c.a) + " AND " + isl_name(c.b) + ": " + isl_name(x) +
                              (std::max(ha, hb) == 2 ? " IS OUT OF IT" : " LOSES " + std::to_string(bu[x].pos - p0) + " PLACES");
            isl_push(mates ? "TEAMMATES CRASH" : leader ? "LEADER IN TROUBLE" : "CRASH", sub, 0xe10600ff, x, 3);
            continue;
        }
        // light contact: in the top 10 or with the watched car, the same pair once in 30 s, one every 8 s (teammates and the leader always)
        bool top = (c.pa > 0 && c.pa <= 10) || (c.pb > 0 && c.pb <= 10), watched = c.a == wc || c.b == wc;
        int key = std::min(c.a, c.b) * 32 + std::max(c.a, c.b);
        bool just_passed = isl_pass_news.count(key) && t - isl_pass_news[key] < 6.0;   // the pass of the same two cars was just news
        if ((top || watched || mates || leader) && !just_passed && t - coll_pair[key] > 30.0 && (t - last_contact > 8.0 || mates || leader)) {
            coll_pair[key] = last_contact = t;
            bool front = (c.pa > 0 && c.pa <= 5) || (c.pb > 0 && c.pb <= 5);
            isl_push(mates ? "TEAMMATES COLLIDE" : "CONTACT", isl_name(c.a) + " AND " + isl_name(c.b), 0xe10600ff, c.a != me ? c.a : c.b,
                     front || watched || mates || leader ? 2 : 1);
        }
    }
    (void)coll_last;
    int lead_lap = 0;
    for (int i = 0; i < 24; i++)
        if (bu[i].name[0] && bu[i].res == 2 && bu[i].pos > 0 && i != me && bu[i].lap > lead_lap)
            lead_lap = bu[i].lap;
    std::string_view cl = island_close;
    int close_n = cl == "10" ? 10 : cl == "5" ? 5 : 0;
    for (int i = 0; i < 24; i++) {
        if (!bu[i].name[0] || i == me)
            continue;
        Car &c = cs[i];
        const BpU &u = bu[i];
        // pit stops (top 10 or the watched car): in at pit status >= 1, out back at 0
        if (c.pit_prev == 0 && u.pit >= 1) {
            c.cmp_in = u.cmp;
            c.pos_in = u.pos;
            c.pit_t = t;
        } else if (c.pit_prev >= 1 && u.pit == 0 && c.pit_t > 0) {
            if (race && isl_lights_t > 0 && u.res == 2 && t - c.pit_t > 5.0 && t - c.pit_t < 180.0 && (c.pos_in <= 10 || i == wc)) {
                std::string a = isl_tyre(uint8_t(c.cmp_in)), b = isl_tyre(u.cmp);
                std::string tyres = !b.empty() ? (!a.empty() && a != b ? a + " TO " + b : "NEW " + b + "S") : "NEW TYRES";
                isl_push("PIT STOP", isl_name(i) + ": " + tyres + ", OUT P" + std::to_string(u.pos), 0x3b82f6ff, i, c.pos_in <= 5 ? 2 : 1);
            }
            c.pit_t = 0;
        }
        c.pit_prev = u.pit;
        if (u.res != 2 || u.pos == 0)
            continue;
        // spin / stopped on track: from racing speed to a crawl, no collision just before
        if (u.kmh >= 100) {
            c.fast_t = t;
            c.pos_fast = u.pos;
        }
        if (live && u.pit == 0 && u.kmh < 25 && t - c.fast_t < 3.0 && c.judge_t == 0 && t - isl_incident_t[i] > 15.0 && t - c.coll_t > 4.0)
            c.judge_t = t + 2.5;
        if (c.judge_t && t >= c.judge_t) {
            c.judge_t = 0;
            // 0.2.27: 3+ cars "stopping" together is the field slowing at once (a restart, the start, data that just came in), not
            // an incident (2026-11-27 log: 12 STOPPED ON TRACK at the same time after a restart)
            int together = 0;
            for (int j = 0; j < 24; j++)
                together += j != i && (cs[j].judge_t != 0 || std::fabs(cs[j].stop_seen - t) < 3.0);
            c.stop_seen = t;
            if (together >= 2)
                continue;
            if (!isl_neutral() && t - isl_incident_t[i] > 15.0 && t - c.coll_t > 4.0 && u.pit == 0) {
                isl_incident_t[i] = t;
                bool moving = u.kmh > 40;
                int lost = c.pos_fast ? u.pos - c.pos_fast : 0;
                std::string sub = isl_name(i) + (moving ? (lost > 0 ? " SPINS, LOSES " + std::to_string(lost) + (lost == 1 ? " PLACE" : " PLACES") : " SPINS")
                                                        : " STOPS ON TRACK, P" + std::to_string(u.pos));
                isl_push(c.pos_fast == 1 ? "LEADER IN TROUBLE" : moving ? "SPIN" : "STOPPED ON TRACK", sub, 0xf2c230ff, i,
                         c.pos_fast <= 10 || i == wc || !moving ? 3 : 2);
            }
        }
        // comeback drive: in the top 10, 5 / 8 / 12 places up from the grid (from lap 3)
        if (race && u.grid > 0 && u.pos <= 10 && lead_lap >= 3) {
            int up = int(u.grid) - int(u.pos), th = up >= 12 ? 12 : up >= 8 ? 8 : up >= 5 ? 5 : 0;
            if (th > c.comeback) {
                c.comeback = th;
                isl_push("COMEBACK", isl_name(i) + " UP " + std::to_string(up) + " PLACES: P" + std::to_string(u.grid) + " TO P" + std::to_string(u.pos),
                         0x2fbf71ff, i, 2);
            }
        }
        // closing in / overtake range: top 5 or 10 (island_close), gap to the car ahead sampled at each lap
        int front = u.pos >= 2 ? by_pos(u.pos - 1) : -1;
        bool ok = close_n && live && u.pos >= 2 && u.pos <= close_n && front >= 0 && bu[front].res == 2 && bu[front].pit == 0 && u.pit == 0 &&
                  u.lap >= 3 && u.gap > 0;
        if (u.lap != c.last_lap) {
            c.last_lap = u.lap;
            if (!ok || front != c.front) {
                c.ns = 0;
                c.front = front;
            }
            if (ok) {
                c.g[0] = c.g[1], c.g[1] = c.g[2], c.g[2] = u.gap;
                c.ns = std::min(c.ns + 1, 3);
                if (c.ns == 3 && c.g[0] >= c.g[1] + 250 && c.g[1] >= c.g[2] + 250 && c.g[2] < 3000 && c.g[2] >= 1000 && u.lap >= c.close_lap) {
                    c.close_lap = u.lap + 3;
                    double rate = double(c.g[0] - c.g[2]) / 2000.0;
                    char r[24];
                    snprintf(r, sizeof r, " (-%.1f S A LAP)", rate);
                    isl_push("CLOSING IN", isl_name(i) + " " + isl_s(c.g[2] / 1000.0) + " BEHIND " + isl_name(front) + " FOR P" +
                                               std::to_string(u.pos - 1) + r, 0xf2c230ff, i, 2);
                }
            }
        }
        if (ok && front == c.front) {
            if (u.gap >= 1300)
                c.armed = true;
            else if (u.gap < 1000 && c.armed && u.lap >= c.range_lap) {
                c.armed = false;
                c.range_lap = u.lap + 2;
                isl_push("IN OVERTAKE RANGE", isl_name(i) + " ON " + isl_name(front) + " FOR P" + std::to_string(u.pos - 1), 0xf2c230ff, i, 2);
            }
        }
    }
    // 5 laps to go, last lap (races of 8 laps or more)
    if (race && bs.laps >= 8 && lead_lap > 0 && isl_lights_t > 0) {
        int to_go = int(bs.laps) - lead_lap + 1, p1 = by_pos(1), p2 = by_pos(2);
        std::string sub = p1 >= 0 && p2 >= 0 ? isl_name(p1) + " LEADS " + isl_name(p2) + (bu[p2].gap > 0 ? " BY " + isl_s(bu[p2].gap / 1000.0) : "") : "";
        if (to_go == 5 && !told5) {
            told5 = 1;
            isl_push("5 LAPS TO GO", sub, 0xffffffff, p1, 2);
        } else if (to_go == 1 && !told_last) {
            told_last = 1;
            isl_push("LAST LAP", sub, 0xffffffff, p1, 3);
        }
    }
}

// ---- practice and qualifying (bu_mu held, every 0.1 s) ------------------------------------------------------------------------
// PROVISIONAL POLE (TOP OF THE TIMES in practice) with the time and the gain, IMPROVES TO P# (top 10 or the watched car, right after
// it crossed the line), LAP DELETED (a flying lap made invalid, top 10 or the watched car), DROP ZONE (Q1 / Q2, the last 5 minutes)
// and 1 MINUTE LEFT.
const char *isl_session_name(int t)
{
    static const char *n[15] = {"", "FP1", "FP2", "FP3", "PRACTICE", "Q1", "Q2", "Q3", "SHORT QUALI", "ONE-SHOT QUALI",
                                "SQ1", "SQ2", "SQ3", "SHORT SHOOTOUT", "ONE-SHOT SHOOTOUT"};
    return t >= 1 && t <= 14 ? n[t] : "";
}

void isl_session_story(double t, int wc)
{
    int type = bs.type;
    struct Q {
        uint8_t pos = 0, lap = 0, inv = 0;
        double cross_t = -100, drop_t = -100;
    };
    static Q q[24];
    static int last_type = -1, p1 = -1, told_min = 0, last_left = 0;
    static uint32_t p1_ms = 0;
    static double last_imp = -100;
    if (type != last_type) {
        last_type = type;
        for (auto &x : q)
            x = Q{};
        p1 = -1, p1_ms = 0, told_min = 0, last_left = 0;
    }
    bool quali = type >= 5 && type <= 14, practice = type >= 1 && type <= 4;
    if (!(quali || practice) || bs.paused)
        return;
    int me = g_player.load(), cars = 0;
    for (int i = 0; i < 24; i++)
        cars += bu[i].name[0] ? 1 : 0;
    int cut = type == 5 || type == 10 ? 10 + (cars - 10) / 2 : type == 6 || type == 11 ? 10 : 0;
    if (bs.left > 0 && bs.left <= 60 && last_left > 60 && !told_min) {
        told_min = 1;
        isl_push("1 MINUTE LEFT", isl_session_name(type), 0xffffffff, -1, 3);
    }
    last_left = bs.left;
    for (int i = 0; i < 24; i++) {
        const BpU &u = bu[i];
        Q &c = q[i];
        if (!u.name[0] || i == me) {
            c = Q{};
            continue;
        }
        if (c.lap && u.lap != c.lap)
            c.cross_t = t;
        bool shown = (u.pos > 0 && u.pos <= 10) || i == wc;
        // a flying lap made invalid
        if (c.lap && !c.inv && u.inv && u.drv == 1 && shown && quali)
            isl_push("LAP DELETED", isl_name(i) + " (P" + std::to_string(u.pos) + ")", 0xf2c230ff, i, i == wc || u.pos <= 3 ? 2 : 1);
        // up the order right after a lap (not P1: that is the pole news)
        if (c.pos > 0 && u.pos > 1 && u.pos < c.pos && t - c.cross_t < 4.0 && shown && (t - last_imp > 6.0 || i == wc)) {
            last_imp = t;
            isl_push("IMPROVES TO P" + std::to_string(u.pos), isl_name(i) + (u.last ? " " + isl_laptime(u.last / 1000.0f) : ""), 0x2fbf71ff, i,
                     i == wc ? 2 : 1);
        }
        // into the drop zone (Q1 / Q2, the last 5 minutes)
        if (cut > 0 && c.pos > 0 && c.pos <= cut && u.pos > cut && bs.left > 0 && bs.left <= 300 && t - c.drop_t > 60.0) {
            c.drop_t = t;
            isl_push("DROP ZONE", isl_name(i) + " FALLS TO P" + std::to_string(u.pos), 0xe10600ff, i, 2);
        }
        c.pos = u.pos, c.lap = u.lap, c.inv = u.inv;
    }
    // a new P1
    int now1 = -1;
    for (int i = 0; i < 24; i++)
        if (bu[i].name[0] && bu[i].pos == 1 && i != me)
            now1 = i;
    if (now1 >= 0 && now1 != p1) {
        uint32_t ms = bu[now1].last;
        if (p1 >= 0 && ms > 0) {
            std::string sub = isl_name(now1) + " " + isl_laptime(ms / 1000.0f);
            if (p1_ms > ms) {
                char g[16];
                snprintf(g, sizeof g, " (-%.3f)", (p1_ms - ms) / 1000.0);
                sub += g;
            }
            isl_push(quali ? "PROVISIONAL POLE" : "TOP OF THE TIMES", sub, 0xa855f7ff, now1, quali ? 3 : 2);
        }
        p1 = now1;
        p1_ms = ms;
    }
}

// The game's events and the race control results become island events; the snapshot for the painter is refreshed.
void isl_frame()
{
    if (!island_on())
        return;
    static double next = 0;
    double t = now();
    // the island key: opens / closes the menu with the mouse cursor (and shows a hidden island again)
    {
        static int vk = 0;
        static double vk_at = -10;
        static bool was = false;
        if (t - vk_at > 1.0) {
            vk_at = t;
            vk = key_vk(island_key);
            if (vk && vk == key_vk(hotkey))
                vk = 0;   // the same key as spectate on/off: the spectate key wins
        }
        bool down = vk && (GetAsyncKeyState(vk) & 0x8000) && game_in_front();
        if (down && !was)
            isl_cmd_key = 1;
        was = down;
    }
    // the news key: the camera goes to the car of the news the island shows (an overtake, contact, a penalty...). Spectating is
    // switched on first when it is off; the director sees a manual change and waits its 60 s.
    {
        static int vk = 0;
        static double vk_at = -10;
        static bool was = false;
        static int pend = -1;
        static double pend_until = 0;
        if (t - vk_at > 1.0) {
            vk_at = t;
            vk = key_vk(news_key);
            if (vk && (vk == key_vk(hotkey) || vk == key_vk(island_key)))
                vk = 0;   // the same key as spectate on/off or the island menu: those win
            isl_news_vk = vk;
        }
        bool down = vk && (GetAsyncKeyState(vk) & 0x8000) && game_in_front();
        if (down && !was) {
            int car = isl_news_car.load();
            // a car whose flags were never read (they are only read while you watch) counts as racing
            bool known_out = car >= 0 && cf(uint32_t(car)).t > 0 && !car_racing(uint32_t(car));
            if (car >= 0 && t <= isl_news_until.load() && !known_out) {
                if (!active && !manual_on)
                    toggle_spectate("news key");
                pend = car;
                pend_until = t + 3.0;
            } else {
                LOG("%s news key: no news car on the island right now", tstamp().c_str());
            }
        }
        was = down;
        if (pend >= 0 && active) {
            auto r = swofty::spectator::follow(swofty::cars::live::Car(uint32_t(pend)));
            LOG("%s news key: watch car %d -> %s", tstamp().c_str(), pend, swofty::result_name(r));
            if (tvd_enabled())
                g_tvd.hold(pend, now(), 15.0);   // the director waits 15 s on it, not the 60 s of a manual change
            pend = -1;
        } else if (pend >= 0 && t > pend_until) {
            pend = -1;
        }
    }
    // the menu's commands
    if (isl_cmd_spectate.exchange(0))
        toggle_spectate("island");
    int d = isl_cmd_dir.exchange(-1);
    if (d >= 0 && d <= 3) {
        g_dir_override = d;
        static const char *names[4] = {"OFF", "BROADCAST", "TOP 10", "EVERY ACTION"};
        LOG("%s island: camera director %s (for this session)", tstamp().c_str(), names[d]);
        isl_push("CAMERA DIRECTOR", names[d], 0x3b82f6ff, -1, 3);
    }
    int c = isl_cmd_cam.exchange(0);
    if ((c == 1 || c == 2) && active) {
        auto r = swofty::spectator::set_camera(c == 1 ? swofty::spectator::Camera::tv_pod : swofty::spectator::Camera::broadcast);
        LOG("%s island: camera %s -> %s", tstamp().c_str(), c == 1 ? "TV pod" : "broadcast", swofty::result_name(r));
    }
    int step = isl_cmd_step.exchange(0);
    if (step && active) {
        std::vector<std::pair<int, int>> order;   // (position, car)
        {
            std::lock_guard<std::mutex> g(bu_mu);
            for (int i = 0; i < 24; i++)
                if (bu[i].name[0] && bu[i].res == 2 && bu[i].pos > 0)
                    order.push_back({bu[i].pos, i});
        }
        std::sort(order.begin(), order.end());
        if (!order.empty()) {
            int cur = g_view_car.load(), k = -1;
            for (size_t i = 0; i < order.size(); i++)
                if (order[i].second == cur)
                    k = int(i);
            int n = int(order.size());
            // from a car that is not in the order (your own car, a car that is out): next = the leader, previous = the last car
            int target = k < 0 ? order[step > 0 ? 0 : n - 1].second : order[((k + step) % n + n) % n].second;
            auto r = swofty::spectator::follow(swofty::cars::live::Car(uint32_t(target)));
            LOG("%s island: %s car -> %d: %s", tstamp().c_str(), step > 0 ? "next" : "previous", target, swofty::result_name(r));
        }
    }
    if (t < next)
        return;
    next = t + 0.1;
    // new game events since the last look
    static unsigned seen = 0;
    IslSnap s;
    {
        std::lock_guard<std::mutex> g(bu_mu);
        unsigned long long last = bu_last.load();
        s.udp = last && GetTickCount64() - last < 3000;
        // overtakes: a pass is news only if it sticks (2.5 s later the car is still ahead) and it matters; see isl_pass
        struct Pass {
            int a, b;
            double t;
        };
        static std::vector<Pass> pend;
        int wc0 = g_view_car.load();
        for (const BpE &e : be) {
            if (e.id <= seen)
                continue;
            seen = e.id;
            if (t - e.t > 8.0)
                continue;
            std::string k = e.k;
            if (k == "OVTK") {
                bool pit = (e.a < 24 && bu[e.a].pit) || (e.b < 24 && bu[e.b].pit);
                if (e.a < 24 && e.b < 24 && !pit)
                    pend.push_back({e.a, e.b, t});   // judged in 2.5 s: did it stick?
            } else if (k == "COLL") {
                isl_coll(e.a, e.b, t);   // judged 2 s later in isl_story: crash or contact
            } else if (k == "RTMT") {
                isl_push("RETIREMENT", isl_name(e.a), 0xe10600ff, e.a, 3);
            } else if (k == "FTLP") {
                static float best = 0;
                static int best_gen = -1;
                if (best_gen != isl_gen)
                    best_gen = isl_gen, best = 0;
                std::string sub = isl_name(e.a);
                if (e.f > 20.0f && e.f < 600.0f) {
                    sub += " " + isl_laptime(e.f);
                    if (best > 0 && e.f < best) {
                        char g[16];
                        snprintf(g, sizeof g, " (-%.3f)", best - e.f);
                        sub += g;
                    }
                    best = e.f;
                }
                isl_push("FASTEST LAP", sub, 0xa855f7ff, e.a);
            } else if (k == "PENA") {
                // only real penalties (drive-through 0, stop-go 1, time 4, disqualified 6): no warnings or lap invalidations
                if (e.c == 0 || e.c == 1 || e.c == 4 || e.c == 6) {
                    std::string what = e.c == 0 ? "DRIVE-THROUGH" : e.c == 1 ? "STOP-GO" : e.c == 6 ? "DISQUALIFIED"
                                     : e.d > 0 && e.d < 255 ? std::to_string(e.d) + " S" : "TIME PENALTY";
                    std::string why = isl_infringement(e.b);
                    isl_push(e.c == 6 ? "DISQUALIFIED" : "PENALTY", isl_name(e.a) + ": " + what + (why.empty() ? "" : " - " + why), 0xf2c230ff, e.a, 2);
                }
            } else if (k == "SCAR") {
                static const char *type[4] = {"SAFETY CAR", "SAFETY CAR", "VIRTUAL SAFETY CAR", "FORMATION LAP"};
                static const char *ev[4] = {"DEPLOYED", "IN THIS LAP", "IN", "RACE RESUMES"};
                isl_push(type[e.a < 4 ? e.a : 0], ev[e.b < 4 ? e.b : 0], 0xf2c230ff, -1, 3);
            } else if (k == "RDFL") {
                isl_red = true;
                isl_red_t = t;
                isl_push("RED FLAG", "SESSION SUSPENDED", 0xe10600ff, -1, 3);
            } else if (k == "LGOT") {
                isl_red = false;
                isl_lights_t = t;
                isl_gen++;
                isl_colls.clear();
                isl_push("LIGHTS OUT", "AND AWAY WE GO", 0x2fbf71ff, -1, 3);
            } else if (k == "SSTA") {
                isl_lights_t = 0;   // a (re)started session: the last race's lights out does not count (stories wait for the next one)
            } else if (k == "CHQF") {
                isl_push("CHEQUERED FLAG", "", 0xffffffff, -1, 3);
            }
        }
        for (size_t i = 0; i < pend.size();) {
            if (t - pend[i].t < 2.5) {
                i++;
                continue;
            }
            isl_pass(pend[i].a, pend[i].b, pend[i].t, t);
            pend.erase(pend.begin() + long(i));
        }
        isl_story(t, wc0);
        isl_session_story(t, wc0);
        // the lap: the highest lap of the cars still racing, not your own car (after a red-flag restart your parked car can be P1 at lap 0)
        // the red flag is over at lights out, or when most cars are out of the pit lane again (a restart behind the safety car)
        if (isl_red && t - isl_red_t > 60.0) {
            int on = 0, all = 0;
            for (int i = 0; i < 24; i++)
                if (bu[i].name[0] && bu[i].res == 2) {
                    all++;
                    on += bu[i].pit == 0 && bu[i].kmh > 60;
                }
            if (all > 0 && on * 2 > all)
                isl_red = false;
        }
        int lead_lap = 0, me = g_player.load();
        for (int i = 0; i < 24; i++)
            if (bu[i].name[0] && bu[i].res == 2 && bu[i].pos > 0 && i != me && bu[i].lap > lead_lap)
                lead_lap = bu[i].lap;
        s.lap = lead_lap;
        s.laps = bs.laps;
        s.race = bs.type >= 15 && bs.type <= 17;   // Race, Race 2, Race 3
        s.stype = bs.type;
        s.left = bs.left;
        s.paused = bs.paused != 0;
        bool yellow = false;
        for (int z = 0; z < bs.nz; z++)
            yellow |= bs.zf[z] == 3;
        s.flag = isl_red ? 4 : bs.sc == 1 ? 2 : bs.sc == 2 ? 3 : bs.sc == 3 ? 5 : yellow ? 1 : 0;
        int wc = g_view_car.load();
        if (wc >= 0 && wc < 24)
            s.watched = (bu[wc].pos ? "P" + std::to_string(bu[wc].pos) + " " : std::string()) + isl_name(wc);
    }
    // race control results
    static double rc_seen = 0;
    if (rc_msg_t.load() > rc_seen) {
        rc_seen = rc_msg_t.load();
        std::lock_guard<std::mutex> g(rc_msg_mu);
        isl_push("RACE CONTROL", rc_msg, 0xf2c230ff, -1, 3);
    }
    s.spectating = active;
    bool session = s.race || (s.stype >= 1 && s.stype <= 14);   // a race, practice or qualifying (not time trial)
    s.live = s.udp && session && !s.paused && !race_over;   // not in menus, not paused, not after the finish
    if ((std::string_view(island) == "on" || std::string_view(island) == "spectate") && !active)
        s.live = false;   // "only while spectating" (the default): not while you drive
    std::string_view m = dir_mode();
    s.dir_mode = m == "broadcast" ? 1 : m == "top10" ? 2 : m == "action" ? 3 : 0;
    s.dir_paused = s.dir_mode ? g_dir_paused.load() : -1;
    s.cam = g_view_cam.load();
    std::lock_guard<std::mutex> g(isl_mu);
    isl_snap = s;
}

// ---- painting (render thread) -----------------------------------------------------------------------------------------------

ov::ui::State isl_ui;
bool isl_menu = false, isl_focus = false;

void isl_text(ov::Paint *p, float x, float y, float size, uint32_t rgba, uint32_t align, const std::string &s, float tracking = 0)
{
    ov::TextStyle st;
    st.size = size;
    st.rgba = rgba;
    st.align = align;
    st.tracking = tracking;
    ov::text(p, x, y, st, s);
}

uint32_t isl_flag_color(int f)
{
    return f == 1 || f == 2 || f == 3 || f == 5 ? 0xf2c230ff : f == 4 ? 0xe10600ff : 0x2fbf71ff;
}

const char *isl_flag_word(int f)
{
    return f == 1 ? "YELLOW" : f == 2 ? "SAFETY CAR" : f == 3 ? "VSC" : f == 4 ? "RED FLAG" : f == 5 ? "FORMATION" : "GREEN";
}

// frame-rate independent easing: move `v` toward `target` with a time constant of 1/rate seconds
float isl_ease(float v, float target, float dt, float rate)
{
    return v + (target - v) * (1.0f - std::exp(-dt * rate));
}

void isl_release()
{
    if (isl_focus) {
        ov::focus(false);
        isl_focus = false;
    }
}

void isl_paint(ov::Paint *p, void *)
{
    if (!island_on() || !ov::v2()) {
        isl_menu = false;
        isl_release();
        return;
    }
    double t = now();
    // the key: hidden -> show + menu; menu closed -> open it (with the cursor); menu open -> close it
    if (isl_cmd_key.exchange(0)) {
        if (isl_hidden) {
            isl_hidden = false;
            isl_menu = true;
        } else {
            isl_menu = !isl_menu;
        }
        if (isl_menu) {
            rc_warm = true;   // race control is looked for now, so a click is answered at once
            if (!isl_focus && ov::focus(true) != ov::Result::unavailable)
                isl_focus = true;
        }
    }
    if (isl_hidden) {
        isl_menu = false;
        isl_release();
        return;
    }
    IslSnap s;
    IslEvent ev;
    bool have_ev = false;
    static double ev_start = 0;
    static double ev_len = 4.0;
    bool ev_cut = false;   // a bigger news cut in: it slides in fresh
    {
        std::lock_guard<std::mutex> g(isl_mu);
        s = isl_snap;
        if (!s.live) {   // hidden (menus, driving, paused): news from now on only, not a backlog when it shows again
            isl_events.clear();
            ev_start = 0;
        }
        if (ev_start == 0)   // nothing on screen: old news is dropped (big news 15 s, other news 8 s, an ordinary pass 6 s)
            while (!isl_events.empty() && t - isl_events.front().qt > (isl_events.front().prio >= 3 ? 15.0 : isl_events.front().prio == 2 ? 8.0 : 6.0)) {
                LOG("island news dropped (too old, %.1f s): %s %s", t - isl_events.front().qt, isl_events.front().title.c_str(), isl_events.front().sub.c_str());
                isl_events.pop_front();
            }
        if (!isl_events.empty()) {
            if (ev_start == 0)
                ev_start = t;
            // priority: big news (new leader, flags, retirement, start, finish, race control) cuts in at once; other news cuts in over
            // an ordinary pass that has been up for 1 s. The news it cuts is dropped.
            if (isl_events.size() > 1 && ev_start > 0) {
                int cur = isl_events[0].prio, nxt = isl_events[1].prio;
                if (nxt > cur && (nxt >= 3 || t - ev_start >= 1.0)) {
                    isl_events.pop_front();
                    ev_start = t;
                    ev_cut = true;
                }
            }
            ev_len = isl_events.front().prio >= 3 ? 5.0 : isl_events.front().prio <= 1 ? 3.0 : 4.0;   // big news stays longer
            if (isl_events.size() > 1)
                ev_len = std::min(ev_len, 2.5);   // more news waiting: this one steps aside after 2.5 s, so the next is not late
            if (t - ev_start > ev_len) {   // this event has had its time: the next one
                isl_events.pop_front();
                while (!isl_events.empty() && isl_events.front().prio <= 1 && t - isl_events.front().qt > 6.0) {
                    LOG("island news dropped (waited %.1f s): %s %s", t - isl_events.front().qt, isl_events.front().title.c_str(), isl_events.front().sub.c_str());
                    isl_events.pop_front();   // an ordinary pass that waited 6 s is old news
                }
                ev_start = isl_events.empty() ? 0 : t;
            }
            if (!isl_events.empty()) {
                ev = isl_events.front();
                have_ev = true;
                static double shown_qt = -1;
                static std::string shown_title;
                if (ev.qt != shown_qt || ev.title != shown_title) {   // a news item comes on screen: how long it waited (for the log)
                    shown_qt = ev.qt, shown_title = ev.title;
                    LOG("island news shown: %s %s (waited %.1f s, %d more waiting)", ev.title.c_str(), ev.sub.c_str(), t - ev.qt,
                        int(isl_events.size()) - 1);
                }
                if (ev.car >= 0) {
                    isl_news_car = ev.car;
                    isl_news_until = t + 1.5;
                }
            }
        }
    }
    if (!s.live) {
        isl_menu = false;
        isl_release();
        return;
    }
    bool reduced = std::string_view(island) == "reduced";
    float sc = ov::ui_scale(p);
    float ps = sc * 0.78f;   // the pill's scale: smaller than the menu
    ov::Rect safe = ov::safe_area(p);
    // geometry: below the game's own top-centre notifications
    static float cw = 0, ch = 0, ev_a = 0, pulse = 0;
    static uint64_t last_ms = 0;
    uint64_t ms = GetTickCount64();
    float dt = last_ms ? std::min(0.1f, float(ms - last_ms) / 1000.0f) : 0.016f;
    last_ms = ms;
    if (ev_cut && !reduced)
        ev_a = 0;   // the news that cut in slides in from the start
    ev_a = reduced ? (have_ev ? 1.0f : 0.0f) : isl_ease(ev_a, have_ev ? 1.0f : 0.0f, dt, 10.0f);
    pulse += dt;
    float mw = 520 * sc, mh = 360 * sc;
    ov::Rect pill{0, 0, 0, 0}, menu{0, 0, 0, 0};
    static IslEvent shown;   // the last news on screen (it fades out after the queue is empty)
    if (have_ev)
        shown = ev;
    if (isl_minimal()) {
        // MINIMAL: nothing while nothing happens; a news card slides in at the bottom left and out again
        float W = 0, H = 0;
        ov::size(p, &W, &H);
        if (ev_a > 0.02f && !shown.title.empty()) {
            float tsz = 17 * ps, ssz = 14 * ps, pad = 16 * ps, w1 = 0, h1 = 0, w2 = 0, h2 = 0;
            ov::measure(p, tsz, shown.title, &w1, &h1);
            w1 += 1.5f * ps * float(shown.title.size());
            ov::measure(p, ssz, shown.sub, &w2, &h2);
            int nvk = isl_news_vk.load();
            bool chip = shown.car >= 0 && nvk;
            float cwm = std::min(std::max(std::max(w1 + (chip ? 76 * ps : 0), w2) + 2 * pad + 6 * ps, 280 * ps), W * 0.36f);
            float chm = shown.sub.empty() ? 40 * ps : 62 * ps, rr = 10 * ps;
            float bx = W * 0.185f - (1.0f - ev_a) * 40 * ps, by = H * 0.955f - chm;
            ov::OpacityScope op(p, ev_a);
            ov::rect_rounded(p, bx, by + 4 * ps, cwm, chm, rr, 0x00000055);
            ov::gradient(p, bx, by, cwm, chm, 0x0b0d12f0, 0x181c25f0, false, rr);
            ov::rect_rounded(p, bx, by, 5 * ps, chm, 2 * ps, shown.color);
            float ty = shown.sub.empty() ? by + chm / 2 : by + 21 * ps;
            isl_text(p, bx + pad, ty, tsz, shown.color, ov::align::left | ov::align::middle, shown.title, 1.5f * ps);
            if (chip) {
                std::string key = nvk >= VK_F1 && nvk <= VK_F12 ? "F" + std::to_string(nvk - VK_F1 + 1) : std::string(1, char(nvk));
                float kx = bx + pad + w1 + 12 * ps, kw = (key.size() > 1 ? 26 : 18) * ps, kh = 18 * ps;
                ov::rect_rounded_outline(p, kx, ty - kh / 2, kw, kh, 4 * ps, 1.0f * ps, 0xffffffa0);
                isl_text(p, kx + kw / 2, ty, 12 * ps, 0xffffffff, ov::align::center | ov::align::middle, key);
                isl_text(p, kx + kw + 6 * ps, ty, 11 * ps, 0xffffffa0, ov::align::left | ov::align::middle, "WATCH", 1.2f * ps);
            }
            if (!shown.sub.empty())
                isl_text(p, bx + pad, by + 44 * ps, ssz, 0xffffffff, ov::align::left | ov::align::middle, shown.sub);
            if (have_ev) {   // how long this news stays
                float left = std::max(0.0f, 1.0f - float((t - ev_start) / ev_len));
                ov::rect_rounded(p, bx + pad, by + chm - 4 * ps, (cwm - 2 * pad) * left, 2 * ps, 1 * ps, (shown.color & 0xffffff00) | 0xb0);
            }
            pill = {bx, by, cwm, chm};
        }
        menu = {(W - mw) / 2, (H - mh) / 2, mw, mh};   // the menu in the middle of the screen, only while it is open
    } else {
    float tw = (have_ev ? 660.0f : 470.0f) * ps, th = (have_ev ? 80.0f : 42.0f) * ps;
    if (cw == 0 || reduced)
        cw = tw, ch = th;
    cw = isl_ease(cw, tw, dt, 14.0f);
    ch = isl_ease(ch, th, dt, 14.0f);
    float x = safe.x + (safe.w - cw) / 2, y = safe.y + 100 * ps, r = std::min(ch / 2, 21 * ps);
    // body: soft shadow, dark glass, a thin edge in the event's colour
    ov::rect_rounded(p, x, y + 4 * ps, cw, ch, r, 0x00000055);
    ov::gradient(p, x, y, cw, ch, 0x0b0d12f0, 0x181c25f0, false, r);
    uint32_t edge = have_ev ? (ev.color & 0xffffff00) | uint32_t(40 + 120 * ev_a) : 0xffffff1e;
    ov::rect_rounded_outline(p, x, y, cw, ch, r, 1.0f * ps, edge);
    float cy = y + 21 * ps;
    uint32_t fc = isl_flag_color(s.flag);
    float dot = 6 * ps;
    if (s.flag != 0 && !reduced) {   // a slow pulse while the flag is not green
        float k = 0.5f + 0.5f * std::sin(pulse * 5.0f);
        ov::circle(p, x + 22 * ps, cy, dot + 4 * ps * k, (fc & 0xffffff00) | uint32_t(70 * (1 - k)));
    }
    ov::circle(p, x + 22 * ps, cy, dot, fc);
    isl_text(p, x + 36 * ps, cy, 14 * ps, fc, ov::align::left | ov::align::middle, isl_flag_word(s.flag), 1.2f * ps);
    std::string mid;
    if (!s.udp)
        mid = "NO UDP DATA";
    else if (!s.race && s.stype >= 1 && s.stype <= 14) {   // practice / qualifying: the session and its time left
        char b[48];
        snprintf(b, sizeof b, "%s  %d:%02d LEFT", isl_session_name(s.stype), s.left / 60, s.left % 60);
        mid = b;
    } else
        mid = s.laps ? "LAP " + std::to_string(s.lap) + "/" + std::to_string(s.laps) : "LAP " + std::to_string(s.lap);
    if (!s.watched.empty())
        mid += "   " + s.watched;
    isl_text(p, x + cw / 2, cy, 16 * ps, 0xffffffff, ov::align::center | ov::align::middle, mid);
    std::string dir = !s.spectating ? "LIVE" : s.dir_mode == 0 ? "MANUAL" : s.dir_paused > 0 ? "PAUSED " + std::to_string(s.dir_paused) + "S" : "AUTO";
    isl_text(p, x + cw - 18 * ps, cy, 13 * ps, s.dir_paused > 0 ? 0xf2c230ff : 0xffffff9a, ov::align::right | ov::align::middle, dir, 1.2f * ps);
    if (ev_a > 0.02f && have_ev && ch > 60 * ps) {
        ov::OpacityScope op(p, ev_a);
        float ey = y + 44 * ps, slide = (1.0f - ev_a) * 14 * ps;
        isl_text(p, x + 22 * ps + slide, ey + 16 * ps, 18 * ps, ev.color, ov::align::left | ov::align::middle, ev.title, 1.5f * ps);
        int nvk = isl_news_vk.load();
        if (ev.car >= 0 && nvk) {   // a small key chip after the title: "G  WATCH"
            float tw2 = 0, th2 = 0;
            ov::measure(p, 18 * ps, ev.title, &tw2, &th2);
            tw2 += 1.5f * ps * float(ev.title.size());
            std::string key = nvk >= VK_F1 && nvk <= VK_F12 ? "F" + std::to_string(nvk - VK_F1 + 1) : std::string(1, char(nvk));
            float kx = x + 22 * ps + slide + tw2 + 12 * ps, kw = (key.size() > 1 ? 26 : 18) * ps, kh = 18 * ps, ky = ey + 16 * ps - kh / 2;
            ov::rect_rounded_outline(p, kx, ky, kw, kh, 4 * ps, 1.0f * ps, 0xffffffa0);
            isl_text(p, kx + kw / 2, ey + 16 * ps, 12 * ps, 0xffffffff, ov::align::center | ov::align::middle, key);
            isl_text(p, kx + kw + 6 * ps, ey + 16 * ps, 11 * ps, 0xffffffa0, ov::align::left | ov::align::middle, "WATCH", 1.2f * ps);
        }
        isl_text(p, x + cw - 22 * ps - slide, ey + 16 * ps, 15 * ps, 0xffffffff, ov::align::right | ov::align::middle, ev.sub);
        // how long this news stays: a thin bar along the bottom that shrinks
        float left = std::max(0.0f, 1.0f - float((t - ev_start) / ev_len));
        float bw = (cw - 2 * r) * left;
        ov::rect_rounded(p, x + r, y + ch - 3 * ps, bw, 2 * ps, 1 * ps, (ev.color & 0xffffff00) | 0xb0);
    }
    pill = {x, y, cw, ch};
    menu = {x + (cw - mw) / 2, y + 88 * ps, mw, mh};   // anchored below the pill's largest size: it does not move
    }
    // input: only the key takes focus (and shows the cursor), with the menu; closing the menu gives it back at once. Hovering does
    // nothing, so the cursor never pops up by itself.
    ov::Input in = ov::input(p);
    bool over_pill = in.x >= 0 && in.inside(pill.x, pill.y, pill.w, pill.h);
    bool over_menu = isl_menu && in.x >= 0 && in.inside(menu.x, menu.y, menu.w, menu.h);
    if (isl_menu && in.focused && in.clicked() && !over_menu && !over_pill)
        isl_menu = false;   // a click outside closes it
    if (!isl_menu) {
        isl_release();
        return;
    }
    // the menu
    ov::ui::Ui ui(p, isl_ui);
    if (ui.back) {
        isl_menu = false;
        isl_release();
        return;
    }
    ov::Rect body = ov::ui::panel(ui, menu, "BROADCAST CONTROL");
    float row = 34 * sc, gap = 8 * sc, yy = body.y;
    bool spect = s.spectating;
    if (ov::ui::toggle(ui, {body.x, yy, body.w, row}, "Spectate (watch the race)", spect))
        isl_cmd_spectate = 1;
    yy += row + gap;
    ov::ui::label(ui, {body.x, yy, body.w, row * 0.7f}, "Camera director", 0xffffffa8);
    yy += row * 0.7f;
    static const char *dn[4] = {"Off", "Broadcast", "Top 10", "Action"};
    float bw = (body.w - 3 * gap) / 4;
    for (int i = 0; i < 4; i++) {
        std::string lbl = std::string(i == s.dir_mode ? "> " : "") + dn[i];
        if (ov::ui::button(ui, {body.x + i * (bw + gap), yy, bw, row}, lbl))
            isl_cmd_dir = i;
    }
    yy += row + gap;
    float hw = (body.w - gap) / 2;
    if (ov::ui::button(ui, {body.x, yy, hw, row}, s.cam == 1 ? "> TV pod" : "TV pod"))
        isl_cmd_cam = 1;
    if (ov::ui::button(ui, {body.x + hw + gap, yy, hw, row}, s.cam == 2 ? "> Broadcast cam" : "Broadcast cam"))
        isl_cmd_cam = 2;
    yy += row + gap;
    if (ov::ui::button(ui, {body.x, yy, hw, row}, "< Previous car"))
        isl_cmd_step = -1;
    if (ov::ui::button(ui, {body.x + hw + gap, yy, hw, row}, "Next car >"))
        isl_cmd_step = 1;
    yy += row + gap;
    ov::ui::label(ui, {body.x, yy, body.w, row * 0.7f}, s.race ? "Race control (click twice to confirm)" : "Race control: in races only",
                  0xffffffa8);
    yy += row * 0.7f;
    // two clicks within 3 s per call, and nothing for 2 s after a call
    static int armed = -1;
    static double armed_t = 0, fired_t = -10;
    if (armed >= 0 && t - armed_t > 3.0)
        armed = -1;
    static const char *rn[3] = {"SAFETY CAR", "VSC", "RED FLAG"};
    float tw3 = (body.w - 2 * gap) / 3;
    bool busy = rc_busy.load();
    if (busy)
        armed = -1;
    for (int i = 0; i < 3; i++) {
        std::string lbl = busy ? std::string("searching...") : armed == i ? std::string("CONFIRM ") + (i == 0 ? "SC" : rn[i]) : rn[i];
        if (ov::ui::button(ui, {body.x + i * (tw3 + gap), yy, tw3, row}, lbl) && s.race && !busy && t - fired_t > 2.0) {
            if (armed == i) {
                rc_request = i;
                fired_t = t;
                armed = -1;
            } else {
                armed = i;
                armed_t = t;
            }
        }
    }
    yy += row + gap;
    if (ov::ui::button(ui, {body.x, yy, hw, row}, "Hide island")) {
        isl_hidden = true;
        isl_menu = false;
        isl_release();
    }
    if (ov::ui::button(ui, {body.x + hw + gap, yy, hw, row}, "Close")) {
        isl_menu = false;
        isl_release();
    }
}
