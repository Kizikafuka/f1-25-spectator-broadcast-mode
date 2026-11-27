// SPDX-License-Identifier: MIT
// Race control: call the safety car, the virtual safety car or a red flag, through the game's own SafetyCarLogicSystem (the method
// of kizi.canned). Included by spectator_hud.cpp inside its anonymous namespace (uses LOG, tstamp).
//
// SafetyCarLogicSystem runs a state machine (Idle, Deploy, Pacing, ..., Red Flag Deploy). The system holds a vector of
// {allocator, transition*}; a transition is {vtable, name, allocator, conditions begin/end, ...}. Every condition keeps its
// result in a 2-byte slot run (condition+0x10 .. +0x18; 01 01 = passed). Between incidents only the first condition of
// Idle_To_Deploy / Idle_To_VSC_Deploy fails (the deployment points). Every frame the condition's update moves each result to
// "previous", clears it and evaluates again, and the transition is checked right after, so a plain write is wiped before the
// check. Instead the updates are wrapped with Swofty's bindings (Sess_ScCond_HazardDetected_Update = safety car,
// Sess_ScCond_TriggerVsc_Update = VSC; the wraps are at the end of spectator_hud.cpp and chain with other addons' wraps, e.g.
// kizi.canned's): the game's update runs, then, while the request window is open and it is our condition, the result is set to
// passed; the game then deploys through its own logic. The other conditions (the game's own limits) are left alone.
// The red flag is deployed with Swofty's binding Sess_RedFlagSystem_Deploy(system, instant) on the game's frame (rc_frame):
// it returns at once when a red flag is already out, else starts the red flag timer and posts the red flag message (the game
// suspends and restarts the race with its own red flag flow). Up to 0.2.12 all three were vtable copies of the condition objects.

enum RcKind { rc_sc = 0, rc_vsc = 1, rc_red = 2 };
const char *rc_name(int k) { return k == rc_sc ? "SAFETY CAR" : k == rc_vsc ? "VIRTUAL SAFETY CAR" : "RED FLAG"; }

std::atomic<int> rc_request{-1};          // set by the island menu; the worker thread does the rest
std::atomic<bool> rc_busy{false};         // the worker is busy (the first search of a session is a heap scan: up to ~15 s)
std::atomic<bool> rc_warm{false};         // look for the game's race control now, before anyone clicks (menu opened, race start)
std::mutex rc_msg_mu;
std::string rc_msg;                       // the last result, for the island ("SAFETY CAR CALLED", "NO RED FLAG: ...")
std::atomic<double> rc_msg_t{0};

void rc_say(const std::string &s)
{
    std::lock_guard<std::mutex> g(rc_msg_mu);
    rc_msg = s;
    rc_msg_t = now();
}

uint64_t rc_q(uintptr_t a)
{
    uint64_t v = 0;
    return kizi::read(a, &v, 8) ? v : 0;
}

std::string rc_str(uintptr_t a)
{
    char b[64] = {};
    if (!a || !kizi::in_image(a) || !kizi::read(a, b, sizeof b - 1))
        return {};
    return b;
}

// A game system's registration key: `lea rax,[rip+KEY]; mov [rsp+0x30],rax ... lea rdx,[rip+"<name>"]`.
// The system object sits on the heap right after a qword holding the key.
uintptr_t rc_key_for(const char *name)
{
    auto code = kizi::image_ranges(true), data = kizi::image_ranges(false);
    uintptr_t s = kizi::find_string(data, name);
    if (!s)
        return 0;
    uintptr_t key = 0;
    kizi::find_all(code, kizi::Pattern("48 8D 15"), [&](uintptr_t a) {
        if (a + 7 + *reinterpret_cast<const int32_t *>(a + 3) != s)
            return true;
        kizi::Pattern p("48 8D 05 ?? ?? ?? ?? 48 89 44 24 30");
        for (uintptr_t b = a - 0xc0; b + 12 <= a; b++)
            if (p.at(reinterpret_cast<const uint8_t *>(b)))
                key = b + 7 + *reinterpret_cast<const int32_t *>(b + 3);
        return key == 0;
    });
    return key;
}

uintptr_t rc_find_transition(uintptr_t sys, const char *name)
{
    for (uintptr_t off = 0x10; off < 0x200; off += 8) {
        uint64_t b = rc_q(sys + off), e = rc_q(sys + off + 8);
        if (!b || e <= b || (e - b) % 0x10 || (e - b) / 0x10 > 128)
            continue;
        for (uint64_t p = b; p < e; p += 0x10) {
            uintptr_t tr = rc_q(p + 8);
            if (tr && rc_str(rc_q(tr + 8)) == name)
                return tr;
        }
    }
    return 0;
}

uintptr_t rc_key = 0, rc_sys = 0;
bool rc_key_tried = false;

uintptr_t rc_system()
{
    if (!rc_key_tried) {
        rc_key_tried = true;
        rc_key = rc_key_for("SafetyCarLogicSystem");
        LOG("race control: SafetyCarLogicSystem key %s", rc_key ? "found" : "NOT found (no safety car / red flag calls)");
    }
    if (!rc_key)
        return 0;
    if (rc_sys && rc_find_transition(rc_sys, "Idle_To_Deploy"))
        return rc_sys;
    rc_sys = 0;
    kizi::each_heap_chunk([&](uintptr_t, const uint8_t *buf, size_t n) {
        auto v = reinterpret_cast<const uint64_t *>(buf);
        for (size_t i = 0; i + 1 < n / 8; i++) {
            uintptr_t obj = v[i + 1];
            if (v[i] == rc_key && obj > 0x10000 && kizi::in_image(rc_q(obj)) && rc_find_transition(obj, "Idle_To_Deploy")) {
                rc_sys = obj;
                return false;
            }
        }
        return true;
    });
    return rc_sys;
}

struct RcForced {
    std::atomic<uintptr_t> obj{0};       // the condition of Idle_To_Deploy / Idle_To_VSC_Deploy
    std::atomic<DWORD> until{0};         // GetTickCount() until which its result is forced to passed
};
RcForced rc_forced[2];                   // safety car, VSC

// Called by the wraps after the game's own update (the game's thread): the result bytes of our condition are set to passed while
// the request window is open.
void rc_force_passed(int k, void *self)
{
    RcForced &f = rc_forced[k];
    if (int(f.until.load() - GetTickCount()) <= 0 || reinterpret_cast<uintptr_t>(self) != f.obj.load())
        return;
    auto p = *reinterpret_cast<uint8_t **>(static_cast<uint8_t *>(self) + 0x10),
         e = *reinterpret_cast<uint8_t **>(static_cast<uint8_t *>(self) + 0x18);
    for (; p && p < e; p += 2)
        *p = 1;
}

// RedFlagSystem: a registered system like SafetyCarLogicSystem (the object right after its key on the heap). +0x40 = a red flag is out.
uintptr_t rc_rf_key = 0, rc_rf_sys = 0;
bool rc_rf_key_tried = false;
std::atomic<uintptr_t> rc_rf_pending{0};   // a red flag to deploy on the next frame: the system

// A real RedFlagSystem: a heap object (not inside the exe: Canned 0.3.9 took a pointer in the exe's data and crashed in Deploy) whose
// vtable is Swofty's vt_Sess_RedFlagSystem and whose +0x150 points to readable memory (Deploy reads [[system+0x150]+0x88]).
bool rf_valid(uintptr_t obj)
{
    static const uintptr_t vt = uintptr_t(swofty::api->resolve("vt_Sess_RedFlagSystem"));
    uint64_t v = 0, p = 0, x = 0;
    if (!vt || !obj || kizi::in_image(obj) || !kizi::read(obj, &v, 8) || v != vt)
        return false;
    return kizi::read(obj + 0x150, &p, 8) && p && !kizi::in_image(p) && kizi::read(p + 0x88, &x, 8);
}

uintptr_t rc_red_system()
{
    if (!rc_rf_key_tried) {
        rc_rf_key_tried = true;
        rc_rf_key = rc_key_for("RedFlagSystem");
        LOG("race control: RedFlagSystem key %s", rc_rf_key ? "found" : "NOT found (no red flag calls)");
    }
    if (!rc_rf_key)
        return 0;
    if (rf_valid(rc_rf_sys))
        return rc_rf_sys;
    rc_rf_sys = 0;
    kizi::each_heap_chunk([&](uintptr_t, const uint8_t *buf, size_t n) {
        auto v = reinterpret_cast<const uint64_t *>(buf);
        for (size_t i = 0; i + 1 < n / 8; i++) {
            uintptr_t obj = v[i + 1];
            if (v[i] == rc_rf_key && rf_valid(obj)) {
                rc_rf_sys = obj;
                return false;
            }
        }
        return true;
    });
    return rc_rf_sys;
}

// the game's frame (frame() in spectator_hud.cpp): a pending red flag is deployed here
void rc_frame()
{
    if (uintptr_t sys = rc_rf_pending.exchange(0)) {
        if (!rf_valid(sys)) {
            LOG("%s race control: the red flag system is not valid any more, nothing called", tstamp().c_str());
            return;
        }
        swofty::game::Sess_RedFlagSystem_Deploy(reinterpret_cast<void *>(sys), false);
        uint8_t out = 0;
        kizi::read(sys + 0x40, &out, 1);
        LOG("%s race control: Sess_RedFlagSystem_Deploy done, red flag %s", tstamp().c_str(), out ? "out" : "NOT out (the game refused it)");
    }
}

void rc_deploy(int k)
{
    const char *what = rc_name(k);
    if (k == rc_red) {
        if (!swofty::game::Sess_RedFlagSystem_Deploy.address() || !swofty::api->resolve("vt_Sess_RedFlagSystem")) {
            rc_say("NO RED FLAG: needs a newer Swofty Launcher");
            LOG("%s race control: Swofty's binding Sess_RedFlagSystem_Deploy is not available", tstamp().c_str());
            return;
        }
        uintptr_t sys = rc_red_system();
        uint8_t out = 0;
        if (!sys) {
            rc_say("NO RED FLAG: not available in this session");
            LOG("%s race control: RED FLAG not available (red flag system not found)", tstamp().c_str());
            return;
        }
        if (kizi::read(sys + 0x40, &out, 1) && out) {
            rc_say("RED FLAG ALREADY OUT");
            return;
        }
        rc_rf_pending = sys;
        rc_say("RED FLAG CALLED");
        LOG("%s race control: RED FLAG called (red flag system %p)", tstamp().c_str(), reinterpret_cast<void *>(sys));
        return;
    }
    bool bound = k == rc_vsc ? swofty::game::Sess_ScCond_TriggerVsc_Update.address() : swofty::game::Sess_ScCond_HazardDetected_Update.address();
    if (!bound) {
        rc_say(std::string("NO ") + what + ": needs a newer Swofty Launcher");
        LOG("%s race control: Swofty's binding %s is not available", tstamp().c_str(),
            k == rc_vsc ? "Sess_ScCond_TriggerVsc_Update" : "Sess_ScCond_HazardDetected_Update");
        return;
    }
    const char *trname = k == rc_sc ? "Idle_To_Deploy" : "Idle_To_VSC_Deploy";
    uintptr_t sys = rc_system();
    uintptr_t tr = sys ? rc_find_transition(sys, trname) : 0;
    uint64_t b = tr ? rc_q(tr + 0x18) : 0, e = tr ? rc_q(tr + 0x20) : 0;
    uintptr_t cond = b && e > b ? rc_q(b) : 0;
    if (!cond || !rc_q(cond + 0x10)) {
        rc_say(std::string("NO ") + what + ": not available in this session");
        LOG("%s race control: %s not available (system %s, transition %s)", tstamp().c_str(), what, sys ? "found" : "not found", tr ? "found" : "not found");
        return;
    }
    std::string others;
    for (uint64_t p = b + 8; p < e; p += 8) {
        uint8_t r[2] = {};
        kizi::read(rc_q(rc_q(p) + 0x10), r, 2);
        if (!r[0] && !r[1])
            others = " (a game limit is not met yet)";
    }
    rc_forced[k].obj = cond;
    rc_forced[k].until = GetTickCount() + 1500;
    rc_say(std::string(what) + " CALLED" + (others.empty() ? "" : ": may not come out, game limit"));
    LOG("%s race control: %s called%s", tstamp().c_str(), what, others.c_str());
}

DWORD WINAPI rc_main(void *)
{
    for (;;) {
        int k = rc_request.exchange(-1);
        if (k >= 0 && k <= 2) {
            rc_busy = true;
            double t0 = now();
            rc_deploy(k);
            // a click made while this call ran is dropped: one call per decision (a VSC clicked during a slow red flag came out
            // right after it)
            int late = rc_request.exchange(-1);
            if (late >= 0)
                LOG("%s race control: %s clicked while busy, ignored", tstamp().c_str(), rc_name(late));
            if (now() - t0 > 1.0)
                LOG("race control: the call took %.1f s", now() - t0);
            rc_warm = false;
            rc_busy = false;
        } else if (rc_warm.exchange(false)) {
            rc_busy = true;
            double t0 = now();
            bool ok = rc_system() != 0;
            if (now() - t0 > 0.5 || !ok)
                LOG("race control: %s in %.1f s", ok ? "ready" : "not found yet", now() - t0);
            rc_busy = false;
        }
        Sleep(50);
    }
}
