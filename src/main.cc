// xlockscreen — Full-screen lock screen for FreeBSD-X (core session component,
// spawned by LockService — not a user app bundle)
//
// Launched automatically by LockService when the screen locks (idle timeout,
// suspend, or explicit lock request). Runs as a trusted overlay (is_shell=true
// gives it the highest compositor priority). Sends LockOpcode::Register so the
// compositor routes all input exclusively to this surface while locked.
//
// Authentication: sends LockOpcode::Unlock with the current username + typed
// password; the compositor calls pam_authenticate() and responds with LockState.
// Or a PIN (xserver/pin.h), where one's set and may be tried now: LockOpcode::UnlockPin,
// sent once all its digits are typed (no Enter needed); when it may not (after a restart,
// 5 wrong ones, a week), the password, saying why.
// On success (LockState.locked_ == 0), the app exits cleanly.
//
// First a curtain: the time, the date, and how the computer is (Wi-Fi, battery, how
// many notices: never what they say). A key or a click lifts it: the name, the picture
// and the password, with Sleep in the corner. Esc, or a minute of nothing, lowers it.

#include "xkit/widget.h"
#include "xkit/translator.h"
#include "xkit/local_time.h"
#include "xkit/application.h"
#include "xkit/xbus_client.h"
#include "xkit/sign_in.h"
#include "shared/icons.h"
#include "shared/protocol.h"
#include "xserver/pin.h"
#include <atomic>
#include <memory>
#include <string>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <ctime>
#include <format>
#include <chrono>
#include <random>
#include <thread>
#include <vector>
#include <pwd.h>
#include <unistd.h>

using namespace fbx::xkit;
using namespace fbx::shared;

// ── Helpers ────────────────────────────────────────────────────────────────────

static std::string currentTime() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), XApplication::hour12() ? "%I:%M" : "%H:%M", &tm);
    return buf[0] == '0' && XApplication::hour12() ? buf + 1 : buf;
}

static std::string currentDate() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
        return localTime(tm, "%A, %B %e", kMonthDay | kWeekday, XApplication::hour12());
}

static const char* currentUser() {
    const char* u = ::getenv("USER");
    return u ? u : "user";
}

// The name to show: the full one from the account, if there's one.
static std::string fullName() {
    if (const passwd* p = ::getpwnam(currentUser()); p && p->pw_gecos && *p->pw_gecos) {
        std::string n(p->pw_gecos);
        n = n.substr(0, n.find(','));
        if (!n.empty()) return n;
    }
    return currentUser();
}

// ── Matrix rain (a background to choose in Settings) ──────────────────────────

namespace rain {
constexpr int kCols = 56, kRows = 32;
constexpr char kChars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz@#$%&*!|";
using Grid = std::vector<std::vector<std::shared_ptr<TextWidget>>>;

static std::shared_ptr<Widget> build(Grid& grid) {
    grid.assign(kRows, {});
    std::vector<std::shared_ptr<Widget>> rows;
    for (auto& cells : grid) {
        std::vector<std::shared_ptr<Widget>> row;
        for (int c = 0; c < kCols; ++c) {
            cells.push_back(std::make_shared<TextWidget>(" ", 22.0f));
            auto box = std::make_shared<ContainerWidget>(cells.back());
            box->setFixedSize(34.0f, 34.0f);
            row.push_back(box);
        }
        auto r = std::make_shared<FlexRow>(row);
        r->setGap(0.0f);
        rows.push_back(r);
    }
    auto col = std::make_shared<FlexColumn>(rows);
    col->setGap(0.0f);
    return col;
}

struct Drop { float head; float speed; int trail; };

// One step, on the UI thread.
static void step(Grid& grid, std::vector<Drop>& drops, std::mt19937& rng) {
    std::uniform_int_distribution<int> ch(0, static_cast<int>(sizeof(kChars)) - 2);
    for (int c = 0; c < kCols; ++c) {
        Drop& d = drops[static_cast<size_t>(c)];
        d.head += d.speed;
        if (d.head >= kRows) d.head -= kRows;
        for (int r = 0; r < kRows; ++r) {
            const int dist = (static_cast<int>(d.head) - r + kRows) % kRows;
            auto& cell = grid[static_cast<size_t>(r)][static_cast<size_t>(c)];
            if (dist > d.trail) {
                if (cell->text() != " ") cell->setText(" ");
                continue;
            }
            const float t = 1.0f - static_cast<float>(dist) / static_cast<float>(d.trail + 1);
            if (dist == 0) cell->setText(std::string(1, kChars[ch(rng)]));
            cell->setColor(dist == 0 ? Color{0.85f, 1.0f, 0.85f, 1.0f} : Color{0.0f, 0.65f * t + 0.05f, 0.08f * t, 1.0f});
        }
    }
}

static std::atomic<bool> g_dark{false};     // the display is: it doesn't rain for nobody

static void start(std::shared_ptr<Grid> grid) {
    auto rng = std::make_shared<std::mt19937>(std::random_device{}());
    auto drops = std::make_shared<std::vector<Drop>>();
    std::uniform_real_distribution<float> speed(0.4f, 1.0f), head(0.0f, kRows - 1.0f);
    std::uniform_int_distribution<int> trail(5, 14);
    for (int c = 0; c < kCols; ++c) drops->push_back({head(*rng), speed(*rng), trail(*rng)});
    std::thread([grid, drops, rng] {
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(g_dark ? 500 : 100));
            if (g_dark) continue;
            XApplication::post([grid, drops, rng] { step(*grid, *drops, *rng); });
        }
    }).detach();
}
}  // namespace rain

// ── App ─────────────────────────────────────────────────────────────────────────

namespace {
using namespace fbx::xkit::signin;

XBusClient* g_xbus = nullptr;   // (the UI thread's)

struct Lock {
    std::shared_ptr<TextWidget> clock, date, small_clock;
    std::shared_ptr<TextWidget> wifi, battery, notices;
    std::shared_ptr<Widget> curtain, curtain_hit, status, auth, sleep, switch_user;
    std::shared_ptr<FlexColumn> ring_col;
    std::shared_ptr<Password> password;
    std::function<void(const std::string&)> unlock;   // (set once connected)
    std::function<void(const std::string&)> try_pin;  // (an empty one asks: may one be tried?)
    std::shared_ptr<ButtonWidget> other_way;          // "Use my password instead", and back
    unsigned pin_digits = 0;   // the PIN's, while it's the PIN that's asked for; 0: the password
    unsigned may_digits = 0;   // ... and while one may be tried at all (the way back to it)
    bool lifted = false;
    int idle = 0;   // seconds lifted with nothing typed

    void lift(int first_char = 0) {
        if (!lifted) {
            lifted = true;
            for (auto& w : {curtain, curtain_hit, status}) w->setVisibility(false);
            for (auto& w : {auth, sleep}) w->setVisibility(true);
        }
        idle = 0;
        if (try_pin && !lifted_asked) { lifted_asked = true; try_pin(""); }
        if (first_char > 0) password->field->setText(password->field->text() + std::string(1, static_cast<char>(first_char)));
        password->field->focus();
        XApplication::requestFrame();
    }
    // The PIN asked for (digits > 0) or the password; the field and the other way's button
    // to match.
    // (keep: what's typed stays, when the answer to "may a PIN be tried?" comes after a key.)
    void usePin(unsigned digits, bool keep = false) {
        pin_digits = digits;
        if (!keep) password->field->setText("");
        password->field->setPlaceholder(tr(digits ? "PIN" : "Password"));
        other_way->setText(tr(digits ? "Use my password instead" : "Use my PIN instead"));
        other_way->setVisibility(may_digits > 0);
        XApplication::requestFrame();
    }
    // xsessiond's answer, asked or tried (pin.h's numbers).
    void pinAnswer(int32_t r, bool tried) {
        namespace pn = fbx::xserver::pin;
        if (const unsigned d = pn::digitsOf(r)) {
            may_digits = d;
            if (!tried) {
                usePin(d, true);
                // Typed already, all of it (a quick hand, before the answer): tried now.
                if (const std::string t = password->field->text(); t.size() == d && pn::valid(t) && try_pin) try_pin(t);
            }
            return;
        }
        if (tried && r == pn::kWrong) { password->refused(tr("That PIN isn't right"), 0); return; }
        const pn::Verdict v = pn::fromAnswer(r);
        if (v.may == pn::May::Wait) { password->refused(tr("That PIN isn't right"), v.wait_s); return; }
        may_digits = 0;
        usePin(0, !tried);   // (only asked: what's typed meanwhile is the password's start)
        if (const char* why = pn::why(v.may); *why) password->say(tr(why));
    }
    bool lifted_asked = false;   // (asked once each time it's lifted)
    void lower() {
        lifted = false;
        lifted_asked = false;
        password->clear();
        for (auto& w : {curtain, curtain_hit, status}) w->setVisibility(true);
        for (auto& w : {auth, sleep}) w->setVisibility(false);
        XApplication::requestFrame();
    }
};

std::shared_ptr<Widget> anchored(std::shared_ptr<Widget> w, StackAnchor a, float top, float right, float bottom, float left) {
    w->setStackAnchor(a);
    w->setMargin(top, right, bottom, left);
    return w;
}
}  // namespace

// Over the wallpaper, in either theme (as the desktop's icons): a dark veil over it and
// light words on that; an alarm in amber. The clock, the name and the falling letters keep
// their display sizes and colours.
constexpr Color kNoWallpaper{0.04f, 0.04f, 0.06f, 1.0f}, kScrim{0.0f, 0.0f, 0.0f, 0.40f}, kAlarm{1.0f, 0.86f, 0.5f, 1.0f};

int main(int /*argc*/, char** /*argv*/) {
    auto lk = std::make_shared<Lock>();

    // ── The curtain: time, date ────────────────────────────────────────────────
    lk->clock = text(currentTime(), 112.0f);
    lk->date = text(currentDate(), textSize(TextRole::LargeTitle), kSoft);
    lk->ring_col = std::make_shared<FlexColumn>();
    lk->ring_col->setCrossAxisAlignment(CrossAxisAlignment::Center);
    lk->ring_col->setGap(10.0f);
    auto curtain = std::make_shared<FlexColumn>(Widgets{lk->clock, lk->date, std::make_shared<Spacer>(0, 330)});   // (above the middle)
    curtain->setGap(2.0f);
    curtain->setCrossAxisAlignment(CrossAxisAlignment::Center);
    lk->curtain = curtain;

    // A click anywhere on it lifts it (over all of it but the alarm's buttons).
    auto hit_area = std::make_shared<ContainerWidget>(nullptr);
    hit_area->setFixedSize(10000.0f, 10000.0f);
    lk->curtain_hit = std::make_shared<GestureDetectorWidget>(hit_area, [lk](float, float) { lk->lift(); }, [lk](float, float dy) { if (dy < -4) lk->lift(); });

    // How the computer is: Wi-Fi, battery, notices (a number, nothing of what they say).
    lk->wifi = text("", textSize(TextRole::Title));
    lk->battery = text("", textSize(TextRole::Subtitle));
    lk->notices = text("", textSize(TextRole::Subtitle));
    auto status = std::make_shared<FlexRow>(Widgets{lk->notices, lk->wifi, lk->battery});
    status->setGap(18.0f);
    status->setCrossAxisAlignment(CrossAxisAlignment::Center);
    lk->status = anchored(status, StackAnchor::BottomRight, 0, 36, 30, 0);

    // ── Lifted: the name, the picture, the password ───────────────────────────
    lk->small_clock = text(currentTime(), textSize(TextRole::Title), kSoft);
    lk->password = std::make_shared<Password>([lk = lk.get()](const std::string& pw) {
        // Enter: the PIN, if that's asked for and it's all digits; else the password.
        if (lk->pin_digits && lk->try_pin && fbx::xserver::pin::valid(pw)) lk->try_pin(pw);
        else if (lk->unlock) lk->unlock(pw);
    });
    // Once a PIN's digits are all typed, it's tried: no Enter needed.
    lk->password->field->setOnChanged([lk = lk.get()](const std::string& t) {
        if (lk->pin_digits && t.size() == lk->pin_digits && lk->try_pin && fbx::xserver::pin::valid(t) && !lk->password->waiting())
            lk->try_pin(t);
    });
    lk->other_way = std::make_shared<ButtonWidget>(tr("Use my password instead"), [lk = lk.get()] {
        lk->usePin(lk->pin_digits ? 0 : lk->may_digits);
        lk->password->field->focus();
    });
    lk->other_way->setVisibility(false);
    auto name = text(fullName(), textSize(TextRole::Display));
    auto auth = std::make_shared<FlexColumn>(Widgets{face(currentUser(), fullName(), 168), std::make_shared<Spacer>(0, 6), name, text(tr("Locked"), textSize(TextRole::Subtitle), kSoft),
                                                     std::make_shared<Spacer>(0, 14), lk->password->all, lk->other_way});
    auth->setGap(6.0f);
    auth->setCrossAxisAlignment(CrossAxisAlignment::Center);
    auth->setMainAxisAlignment(MainAxisAlignment::Center);
    lk->auth = auth;
    // Switch user: shown if this desktop can (xsessiond's, several on a seat).
    lk->switch_user = wideButton(ICON_SWAP, tr("Switch user"), [] {
        if (g_xbus) g_xbus->Call("com.freebsdx.Session", static_cast<uint32_t>(DesktopSessionOpcode::SwitchUser), {}, nullptr);
    });
    lk->switch_user->setVisibility(false);
    auto sleep = std::make_shared<FlexRow>(Widgets{lk->small_clock, lk->switch_user, wideButton(ICON_SLEEP, tr("Sleep"), [] {
        if (g_xbus) g_xbus->Call("com.freebsdx.Power", static_cast<uint32_t>(PowerOpcode::Suspend), {}, nullptr);
    })});
    sleep->setGap(18.0f);
    sleep->setCrossAxisAlignment(CrossAxisAlignment::Center);
    lk->sleep = anchored(sleep, StackAnchor::BottomRight, 0, 30, 26, 0);
    lk->auth->setVisibility(false);
    lk->sleep->setVisibility(false);

    // Background: dark fallback + wallpaper slot + scrim
    auto wallpaper_bg = std::make_shared<ContainerWidget>(nullptr);
    wallpaper_bg->setBackgroundColor(kNoWallpaper);
    wallpaper_bg->setFixedSize(10000.0f, 10000.0f);
    auto wallpaper_slot = std::make_shared<FlexColumn>(Widgets{});
    wallpaper_slot->setFixedSize(10000.0f, 10000.0f);
    auto scrim = std::make_shared<ContainerWidget>(nullptr);
    scrim->setBackgroundColor(kScrim);
    scrim->setFixedSize(10000.0f, 10000.0f);

    auto ringing = std::make_shared<FlexColumn>(Widgets{lk->ring_col, std::make_shared<Spacer>(0, 760)});   // (at the top)
    ringing->setCrossAxisAlignment(CrossAxisAlignment::Center);
    auto root = std::make_shared<StackWidget>(Widgets{wallpaper_bg, wallpaper_slot, scrim, lk->curtain, lk->status, lk->curtain_hit,
                                                      lk->auth, lk->sleep, ringing});
    root->setAlignment(Alignment::Center);

    // Keys: any lifts the curtain (a letter is the password's first); Esc lowers it.
    XApplication::setOnShortcut([lk](const InputMessage& m) {
        lk->password->keyed(m);
        if (m.type_ != InputEventType::KeyPress) return false;
        static constexpr int kMods[] = {42, 54, 29, 97, 56, 100, 125, 126, 58};
        if (std::ranges::find(kMods, m.value_a_) != std::end(kMods)) return false;
        if (!lk->lifted) {
            const int c = m.char_value_;
            lk->lift(c >= 32 && c != 127 && m.value_a_ != 1 && m.value_a_ != 28 ? c : 0);
            return true;
        }
        lk->idle = 0;
        if (m.value_a_ == 1) { lk->lower(); return true; }   // Esc
        return false;
    });

    // Told when the display is dark, all night maybe: nothing is laid out or drawn then, and all
    // as it is by now once it's lit.
    XApplication::setOnShown([](bool shown) { rain::g_dark = !shown; });
    XApplication::setMayRest();
    return XApplication::Run(root, "/tmp/freebsdx.sock",
                              /*sandboxed=*/false, /*is_shell=*/true,
        [lk, wallpaper_slot](XBusClient& xbus) {
            XApplication::setTitle(tr("Lock Screen"));
            g_xbus = &xbus;

            // Load wallpaper from server config
            xbus.Call("com.freebsdx.Wallpaper",
                static_cast<uint32_t>(WallpaperOpcode::GetWallpaper), {},
                [wallpaper_slot](const XBusMessage& resp) {
                    WallpaperSetRequest r{};
                    std::memcpy(&r, resp.payload_, sizeof(r));
                    if (r.path_[0] && wallpaper_slot->children().empty()) {
                        static const ImageFitMode kFitMap[] = {
                            ImageFitMode::Cover, ImageFitMode::Contain,
                            ImageFitMode::Stretch, ImageFitMode::Center
                        };
                        auto fit = kFitMap[r.fit_mode_ < 4 ? r.fit_mode_ : 0];
                        auto img = std::make_shared<ImageWidget>(std::string(r.path_));
                        img->setFixedSize(10000.0f, 10000.0f);
                        img->setFitMode(fit);
                        wallpaper_slot->addChild(img);
                    }
                });

            // Register with LockService — compositor starts exclusive routing
            xbus.Call("com.freebsdx.Lock", static_cast<uint32_t>(LockOpcode::Register), {}, nullptr);
            xbus.Call("com.freebsdx.Session", static_cast<uint32_t>(DesktopSessionOpcode::Info), {}, [lk](const XBusMessage& m) {
                DesktopSessionInfo i{};
                std::memcpy(&i, m.payload_, sizeof(i));
                lk->switch_user->setVisibility(i.can_switch_ != 0);
                XApplication::requestFrame();
            });

            auto ring_col = lk->ring_col;
            auto see_ringing = [&xbus, ring_col] {
                xbus.Call("com.freebsdx.Clock", static_cast<uint32_t>(ClockOpcode::Ringing), {}, [&xbus, ring_col](const XBusMessage& m) {
                    ClockRinging r{};
                    std::memcpy(&r, m.payload_, sizeof(r));
                    ring_col->clearChildren();
                    if (r.count_) {
                        r.first_.label_[sizeof(r.first_.label_) - 1] = '\0';
                        const bool timer = r.first_.kind_ == ClockKind::Timer;
                        auto what = std::make_shared<TextWidget>(r.first_.label_[0] ? std::string(r.first_.label_) : tr(timer ? "Time's up" : "Alarm"), textSize(TextRole::LargeTitle));
                        what->setColor(kAlarm);
                        auto button = [&](const std::string& text, ClockAction a) {
                            auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(text, textSize(TextRole::Subtitle)), [&xbus, id = r.first_.id_, a] {
                                const ClockAct q{id, a};
                                xbus.Call("com.freebsdx.Clock", static_cast<uint32_t>(ClockOpcode::Act), {reinterpret_cast<const uint8_t*>(&q), sizeof(q)}, nullptr);
                            });
                            b->setPadding(12.0f);
                            return b;
                        };
                        auto buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{button(tr("Snooze 10 min"), ClockAction::Snooze), button(tr("Stop"), ClockAction::Stop)});
                        buttons->setGap(12.0f);
                        ring_col->addChild(what);
                        ring_col->addChild(buttons);
                    }
                    XApplication::requestFrame();
                });
            };

            // How the computer is (a number of notices only: the list is never read).
            auto how = [&xbus, lk] {
                xbus.Call("com.freebsdx.Power", static_cast<uint32_t>(PowerOpcode::GetPowerState), {}, [lk](const XBusMessage& m) {
                    PowerState p{};
                    std::memcpy(&p, m.payload_, sizeof(p));
                    lk->battery->setText(p.battery_state_ == 3 ? "" : std::string(p.on_ac_ ? ICON_BOLT : ICON_BATTERY) + " " + std::to_string(p.battery_life_) + "%");
                    XApplication::requestFrame();
                });
                xbus.Call("com.freebsdx.Network", static_cast<uint32_t>(NetworkOpcode::GetStatus), {}, [lk](const XBusMessage& m) {
                    NetworkStatus n{};
                    std::memcpy(&n, m.payload_, sizeof(n));
                    const int dbm = n.signal_strength_;
                    lk->wifi->setText(!n.is_connected_ ? "" : !n.wifi_ ? ICON_NETWORK : fbx::shared::iconAt(ICON_WIFI, dbm >= -55 ? 1.0 : dbm >= -67 ? 0.67 : dbm >= -78 ? 0.34 : 0.0));
                    lk->wifi->setAccessibilityLabel(tr(n.is_connected_ ? "Connected" : "Not connected"));
                    XApplication::requestFrame();
                });
                xbus.Call("com.freebsdx.Notification", static_cast<uint32_t>(NotificationOpcode::ListAll), {}, [lk](const XBusMessage& m) {
                    NotificationCount c{};
                    std::memcpy(&c, m.payload_, sizeof(c));
                    lk->notices->setText(c.unseen_ ? std::string(ICON_BELL) + " " + std::to_string(c.unseen_) : "");
                    lk->notices->setAccessibilityLabel(c.unseen_ ? trf("{0} new notifications", {std::to_string(c.unseen_)}) : std::string());
                    XApplication::requestFrame();
                });   // (its list, the descriptor, isn't taken: it's closed unread)
            };
            xbus.OnBroadcast([see_ringing, how](const XBusMessage& m) {
                if (std::strncmp(m.service_name_, "com.freebsdx.Clock", sizeof(m.service_name_)) == 0) see_ringing();
                else if (std::strncmp(m.service_name_, "com.freebsdx.Network", sizeof(m.service_name_)) == 0) how();
            });
            see_ringing();
            how();

            // Once a second, on the UI thread: the clock, the wait, lowering when left alone.
            // (Drawn again only when one of them changed something, as the sign-in screen.)
            std::thread([lk, how] {
                for (int n = 1;; ++n) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    XApplication::post([lk, how, n] {
                        bool changed = lk->password->waiting();   // (its last second, too)
                        if (const std::string t = currentTime(); t != lk->clock->text()) {
                            lk->clock->setText(t);
                            lk->small_clock->setText(t);
                            lk->date->setText(currentDate());
                            changed = true;
                        }
                        lk->password->second();
                        if (lk->lifted && !lk->password->waiting() && ++lk->idle >= 60 && lk->password->field->text().empty()) lk->lower();
                        if (n % 30 == 0) how();   // (it's drawn when its answer comes)
                        if (changed) XApplication::requestFrame();
                    });
                }
            }).detach();

            // Behind it: the wallpaper, or rain.
            xbus.Call("com.freebsdx.ScreenLock", static_cast<uint32_t>(ScreenLockOpcode::GetPolicy), {},
                [wallpaper_slot](const XBusMessage& resp) {
                    ScreenLockPolicy p{};
                    std::memcpy(&p, resp.payload_, sizeof(p));
                    if (p.background_ != 2) return;
                    auto grid = std::make_shared<rain::Grid>();
                    auto w = rain::build(*grid);
                    wallpaper_slot->clearChildren();
                    wallpaper_slot->addChild(w);
                    rain::start(grid);
                });

            // The PIN, to the lock service (xsessiond checks it, and says when it may not be).
            lk->try_pin = [&xbus, lk = lk.get()](const std::string& pin) {
                LockAuthRequest req{};
                std::strncpy(req.username_, currentUser(), sizeof(req.username_) - 1);
                std::strncpy(req.password_, pin.c_str(), sizeof(req.password_) - 1);
                const bool tried = !pin.empty();
                xbus.Call("com.freebsdx.Lock", static_cast<uint32_t>(LockOpcode::UnlockPin),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [lk, tried](const XBusMessage& resp) {
                    LockState st{};
                    std::memcpy(&st, resp.payload_, sizeof(st));
                    if (tried && st.locked_ == 0) ::_exit(0);   // (as for the password)
                    lk->pinAnswer(st.pin_, tried);
                });
                ::explicit_bzero(req.password_, sizeof(req.password_));
            };
            if (lk->lifted && !lk->lifted_asked) { lk->lifted_asked = true; lk->try_pin(""); }

            // The password, to the lock service (PAM, and its wait after wrong ones).
            lk->unlock = [&xbus, lk = lk.get()](const std::string& pw) {
                LockAuthRequest req{};
                std::strncpy(req.username_, currentUser(), sizeof(req.username_) - 1);
                std::strncpy(req.password_, pw.c_str(), sizeof(req.password_) - 1);
                xbus.Call("com.freebsdx.Lock", static_cast<uint32_t>(LockOpcode::Unlock),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [lk](const XBusMessage& resp) {
                    LockState st{};
                    std::memcpy(&st, resp.payload_, sizeof(st));
                    if (st.locked_ == 0) ::_exit(0);   // authenticated: LockService ends us anyway. (Not exit(): threads still run)
                    lk->password->refused(tr(st.locked_out_ ? "Too many tries" : "That password isn't right"), st.retry_after_s_);
                });
                ::explicit_bzero(req.password_, sizeof(req.password_));
            };
        }, /*transparent_bg=*/false, /*shell_surface_id=*/fbx::shared::kLockSurfaceId);
}
