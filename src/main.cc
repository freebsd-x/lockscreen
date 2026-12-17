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
// On success (LockState.locked_ == 0), the app exits cleanly.

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/xbus_client.h"
#include "shared/protocol.h"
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
    char buf[64];
    std::strftime(buf, sizeof(buf), "%A, %B %e", &tm);
    return buf;
}

static const char* currentUser() {
    const char* u = ::getenv("USER");
    return u ? u : "user";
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

static void start(std::shared_ptr<Grid> grid) {
    auto rng = std::make_shared<std::mt19937>(std::random_device{}());
    auto drops = std::make_shared<std::vector<Drop>>();
    std::uniform_real_distribution<float> speed(0.4f, 1.0f), head(0.0f, kRows - 1.0f);
    std::uniform_int_distribution<int> trail(5, 14);
    for (int c = 0; c < kCols; ++c) drops->push_back({head(*rng), speed(*rng), trail(*rng)});
    std::thread([grid, drops, rng] {
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            XApplication::post([grid, drops, rng] { step(*grid, *drops, *rng); });
        }
    }).detach();
}
}  // namespace rain

// ── App ─────────────────────────────────────────────────────────────────────────

int main(int /*argc*/, char** /*argv*/) {
    // ── Clock & date labels ────────────────────────────────────────────────────
    auto clock_w = std::make_shared<TextWidget>(currentTime(), 72.0f);
    clock_w->setColor(Color{1.0f, 1.0f, 1.0f, 1.0f});
    clock_w->setAlignment(Alignment::Center);

    auto date_w = std::make_shared<TextWidget>(currentDate(), 20.0f);
    date_w->setColor(Color{0.8f, 0.8f, 0.8f, 1.0f});
    date_w->setAlignment(Alignment::Center);

    // ── User label ────────────────────────────────────────────────────────────
    auto user_w = std::make_shared<TextWidget>(
        std::string(currentUser()), 16.0f);
    user_w->setColor(Color{0.85f, 0.85f, 0.85f, 1.0f});
    user_w->setAlignment(Alignment::Center);

    // ── Password field ────────────────────────────────────────────────────────
    auto pw_input = std::make_shared<TextInputWidget>("");
    pw_input->setFixedSize(280.0f, 40.0f);
    pw_input->setPlaceholder("password");
    pw_input->setPasswordMode(true);
    pw_input->setAutofocus(true);

    // ── Status label (empty until auth attempted) ─────────────────────────────
    auto status_w = std::make_shared<TextWidget>("", 14.0f);
    status_w->setColor(Color{1.0f, 0.35f, 0.35f, 1.0f});
    status_w->setAlignment(Alignment::Center);

    // ── Unlock button ─────────────────────────────────────────────────────────
    // Actual unlock logic wired in on_init after xbus is available.
    auto unlock_btn_label = std::make_shared<TextWidget>("Unlock", 15.0f);
    auto unlock_btn = std::make_shared<ButtonWidget>(unlock_btn_label, [](){});

    // ── Layout ────────────────────────────────────────────────────────────────
    // What rings, with its buttons, above the clock (com.freebsdx.Clock).
    auto ring_col = std::make_shared<FlexColumn>();
    ring_col->setCrossAxisAlignment(CrossAxisAlignment::Center);
    ring_col->setGap(10.0f);

    auto center_col = std::make_shared<FlexColumn>(
        std::vector<std::shared_ptr<Widget>>{
            ring_col,
            clock_w,
            std::make_shared<Spacer>(0, 4),
            date_w,
            std::make_shared<Spacer>(0, 48),
            user_w,
            std::make_shared<Spacer>(0, 12),
            pw_input,
            std::make_shared<Spacer>(0, 12),
            unlock_btn,
            std::make_shared<Spacer>(0, 8),
            status_w,
        });
    center_col->setGap(0.0f);
    center_col->setMainAxisAlignment(MainAxisAlignment::Center);
    center_col->setCrossAxisAlignment(CrossAxisAlignment::Center);

    // Background: dark fallback + wallpaper slot + scrim + auth panel
    auto wallpaper_bg = std::make_shared<ContainerWidget>(nullptr);
    wallpaper_bg->setBackgroundColor(Color{0.04f, 0.04f, 0.06f, 1.0f});
    wallpaper_bg->setFixedSize(10000.0f, 10000.0f);

    auto wallpaper_slot = std::make_shared<FlexColumn>(
        std::vector<std::shared_ptr<Widget>>{});
    wallpaper_slot->setFixedSize(10000.0f, 10000.0f);

    // Semi-transparent dark scrim — improves clock/password readability over bright wallpapers
    auto scrim = std::make_shared<ContainerWidget>(nullptr);
    scrim->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 0.45f});
    scrim->setFixedSize(10000.0f, 10000.0f);

    auto auth_panel = std::make_shared<ContainerWidget>(center_col);

    auto root = std::make_shared<StackWidget>(std::vector<std::shared_ptr<Widget>>{
        wallpaper_bg, wallpaper_slot, scrim, auth_panel});
    root->setAlignment(Alignment::Center);

    return XApplication::Run(root, "/tmp/freebsdx.sock",
                              /*sandboxed=*/false, /*is_shell=*/true,
        [clock_w, date_w, pw_input, status_w, unlock_btn, ring_col,
         wallpaper_slot](XBusClient& xbus) {
            XApplication::setTitle("Lock Screen");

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
            {
                XBusMessage reg{};
                reg.magic_ = XBUS_MAGIC;
                std::strncpy(reg.service_name_, "com.freebsdx.Lock",
                             sizeof(reg.service_name_) - 1);
                reg.opcode_ = static_cast<uint32_t>(LockOpcode::Register);
                xbus.Call("com.freebsdx.Lock",
                          static_cast<uint32_t>(LockOpcode::Register),
                          {reinterpret_cast<const uint8_t*>(reg.payload_), 0},
                          nullptr);
            }

            auto see_ringing = [&xbus, ring_col] {
                xbus.Call("com.freebsdx.Clock", static_cast<uint32_t>(ClockOpcode::Ringing), {}, [&xbus, ring_col](const XBusMessage& m) {
                    ClockRinging r{};
                    std::memcpy(&r, m.payload_, sizeof(r));
                    ring_col->clearChildren();
                    if (r.count_) {
                        r.first_.label_[sizeof(r.first_.label_) - 1] = '\0';
                        const bool timer = r.first_.kind_ == ClockKind::Timer;
                        auto what = std::make_shared<TextWidget>(r.first_.label_[0] ? std::string(r.first_.label_) : timer ? "Time's up" : "Alarm", 24.0f);
                        what->setColor(Color{1.0f, 0.86f, 0.5f, 1.0f});
                        auto button = [&](const char* text, ClockAction a) {
                            auto b = std::make_shared<ButtonWidget>(std::make_shared<TextWidget>(text, 16.0f), [&xbus, id = r.first_.id_, a] {
                                const ClockAct q{id, a};
                                xbus.Call("com.freebsdx.Clock", static_cast<uint32_t>(ClockOpcode::Act), {reinterpret_cast<const uint8_t*>(&q), sizeof(q)}, nullptr);
                            });
                            b->setPadding(12.0f);
                            return b;
                        };
                        auto buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{button("Snooze 10 min", ClockAction::Snooze), button("Stop", ClockAction::Stop)});
                        buttons->setGap(12.0f);
                        ring_col->addChild(what);
                        ring_col->addChild(buttons);
                        ring_col->addChild(std::make_shared<Spacer>(0, 32));
                    }
                    XApplication::requestFrame();
                });
            };
            xbus.OnBroadcast([see_ringing](const XBusMessage& m) {
                if (std::strncmp(m.service_name_, "com.freebsdx.Clock", sizeof(m.service_name_)) == 0) see_ringing();
            });
            see_ringing();

            // The clock (it only moved when a broadcast happened by).
            std::thread([clock_w, date_w] {
                while (true) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    XApplication::post([clock_w, date_w] {
                        if (const std::string t = currentTime(); t != clock_w->text()) {
                            clock_w->setText(t);
                            date_w->setText(currentDate());
                        }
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

            // Wire unlock button
            auto do_unlock = [&xbus, pw_input, status_w, unlock_btn]() {
                const std::string& pw = pw_input->text();
                if (pw.empty()) return;

                LockAuthRequest req{};
                std::strncpy(req.username_, currentUser(),
                             sizeof(req.username_) - 1);
                std::strncpy(req.password_, pw.c_str(),
                             sizeof(req.password_) - 1);

                xbus.Call("com.freebsdx.Lock",
                          static_cast<uint32_t>(LockOpcode::Unlock),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                          [status_w, pw_input](const XBusMessage& resp) {
                              LockState st{};
                              std::memcpy(&st, resp.payload_, sizeof(st));
                              if (st.locked_ == 0) {
                                  // Authenticated — LockService kills us shortly
                                  std::exit(0);
                              } else {
                                  status_w->setText("Incorrect password");
                                  pw_input->setText("");
                              }
                          });
            };

            pw_input->setOnSubmit([do_unlock](const std::string&) { do_unlock(); });
            unlock_btn->setOnPressed(do_unlock);
        }, /*transparent_bg=*/false, /*shell_surface_id=*/fbx::shared::kLockSurfaceId);
}
