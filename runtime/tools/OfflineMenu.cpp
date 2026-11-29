// Runtime Baker: the Offline Baker's menu. A picture, how much of the load order still lacks working precombines and previs, how long
// baking the rest takes on this computer, and a button that bakes it (the same pipeline run as the console tool, OfflineBake.cpp).
// The picture is RuntimeBakerOffline.png or .jpg next to this program when there is one, else the one built into it (resource 101),
// else a drawn baking tray.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "OfflineSetup.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Runtime.h"
#include "inject/Plan.h"

// clang-format off
#include <Windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <CommCtrl.h>
#include <ShObjIdl.h>
#include <Shlwapi.h>
// clang-format on

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <memory>
#include <string>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")

namespace fs = std::filesystem;

namespace fobj::offline {
namespace {

using Clock = std::chrono::steady_clock;

enum class State { NoGame, Off, Checking, Ready, Baking, Stopping, Failed };
enum class Ended { None, Done, Stopped, Failed };

constexpr UINT_PTR kTimer = 1;
constexpr int kBake = 101, kClose = 102, kChoose = 103, kWhere = 104;
constexpr int kPictureResource = 101;  // RCDATA: a PNG (RuntimeBakerMenu.png)
// The layout, in pixels at 96 DPI.
constexpr int kWidth = 860, kHeight = 500;

class MenuHost final : public pipeline::IHost {
public:
    bool MainThreadAlive() noexcept override { return true; }
    bool AtMainMenu() noexcept override { return true; }
    void Publish(std::shared_ptr<const inject::PlanTable>) noexcept override {}
};

std::wstring WideOf(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring Grouped(std::uint64_t v) {
    std::wstring digits = std::to_wstring(v), out;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out += L',';
        out += digits[i];
    }
    return out;
}

std::wstring Percent(std::uint32_t part, std::uint32_t whole) {
    if (!part || !whole) return L"0%";
    const double p = 100.0 * part / whole;
    if (p < 0.1) return L"<0.1%";
    return std::format(L"{:.1f}%", p);
}

std::wstring Duration(double seconds) {
    if (seconds < 60) return L"less than a minute";
    const double minutes = seconds / 60.0;
    if (minutes < 20) return std::format(L"about {} minute{}", static_cast<int>(std::ceil(minutes)), std::ceil(minutes) == 1 ? L"" : L"s");
    if (minutes < 90) return std::format(L"about {} minutes", static_cast<int>(std::round(minutes / 5) * 5));
    const double hours = std::round(minutes / 30) / 2;
    return hours == std::floor(hours) ? std::format(L"about {} hours", static_cast<int>(hours)) : std::format(L"about {:.1f} hours", hours);
}

struct App {
    HWND wnd{};
    HWND bake{}, close{}, choose{}, where{};
    HFONT buttonFont{};
    float scale{1.0f};
    Args args;
    Setup setup;
    bool logOpen{false};
    State state{State::Checking};
    Ended ended{Ended::None};
    std::string failure;
    MenuHost host;
    std::unique_ptr<pipeline::Pipeline> pipe;
    bool surveying{false};
    pipeline::RunReport::Survey survey, surveyAtBake;
    bool haveSurvey{false};
    Rates rates;
    pipeline::Progress progress;
    Clock::time_point bakeStart, phaseStart;
    std::string phaseSeen;
    double etaShown{-1};
    Clock::time_point etaAt;
    bool closeWhenFree{false};
    std::unique_ptr<Gdiplus::Bitmap> picture;
    std::uint32_t tick{0};
    std::uint64_t freeDisk{0};  // on the cache drive, read about once a second
    bool lowDisk{false};        // below the bake's iMinFreeDiskMB: a bake would stop at once, so Bake now waits
};

App* g_app = nullptr;

int Px(float v) { return static_cast<int>(std::lround(v * g_app->scale)); }

// The picture built into this program, decoded and copied into a bitmap of its own, so nothing refers to the stream afterwards.
std::unique_ptr<Gdiplus::Bitmap> BuiltInPicture() {
    const HMODULE self = GetModuleHandleW(nullptr);
    const HRSRC res = FindResourceW(self, MAKEINTRESOURCEW(kPictureResource), MAKEINTRESOURCEW(10));  // RT_RCDATA
    const HGLOBAL data = res ? LoadResource(self, res) : nullptr;
    const auto* bytes = data ? static_cast<const BYTE*>(LockResource(data)) : nullptr;
    const DWORD size = res ? SizeofResource(self, res) : 0;
    if (!bytes || !size) return nullptr;
    IStream* stream = SHCreateMemStream(bytes, size);
    if (!stream) return nullptr;
    std::unique_ptr<Gdiplus::Bitmap> out;
    {
        Gdiplus::Bitmap decoded(stream);
        const INT w = static_cast<INT>(decoded.GetWidth()), h = static_cast<INT>(decoded.GetHeight());
        if (decoded.GetLastStatus() == Gdiplus::Ok && w > 0 && h > 0) {
            out = std::make_unique<Gdiplus::Bitmap>(w, h, PixelFormat32bppPARGB);
            Gdiplus::Graphics g(out.get());
            g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
            if (out->GetLastStatus() != Gdiplus::Ok || g.DrawImage(&decoded, 0, 0, w, h) != Gdiplus::Ok) out.reset();
        }
    }
    stream->Release();
    return out;
}

void LoadPicture(App& app) {
    std::wstring self(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (n && n < self.size()) {
        self.resize(n);
        const fs::path folder = fs::path(self).parent_path();
        for (const wchar_t* name : {L"RuntimeBakerOffline.png", L"RuntimeBakerOffline.jpg", L"RuntimeBakerOffline.jpeg"}) {
            std::error_code e;
            if (!fs::exists(folder / name, e)) continue;
            auto bitmap = std::make_unique<Gdiplus::Bitmap>((folder / name).c_str());
            if (bitmap->GetLastStatus() == Gdiplus::Ok && bitmap->GetWidth() > 0) {
                app.picture = std::move(bitmap);
                return;
            }
        }
    }
    app.picture = BuiltInPicture();
}

void OpenLog(App& app) {
    if (app.logOpen) Log().Close();
    Logger::Options logOptions;
    logOptions.countersInterval = std::chrono::seconds(0);
    Log().Open(app.setup.options.cacheRoot, L"RuntimeBakerOffline", "Runtime Baker offline menu", logOptions);
    app.logOpen = true;
}

void Layout(App& app) {
    const int w = Px(120), h = Px(34), y = Px(kHeight - 58);
    SetWindowPos(app.bake, nullptr, Px(kWidth - 28) - w, y, w, h, SWP_NOZORDER);
    SetWindowPos(app.close, nullptr, Px(kWidth - 40) - 2 * w, y, w, h, SWP_NOZORDER);
    SetWindowPos(app.choose, nullptr, Px(380), Px(272), Px(210), h, SWP_NOZORDER);  // under the not-found text, clear of Close
    SetWindowPos(app.where, nullptr, Px(380), y, Px(180), h, SWP_NOZORDER);         // under the cache line
    if (app.buttonFont) DeleteObject(app.buttonFont);
    app.buttonFont = CreateFontW(-Px(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI");
    for (HWND b : {app.bake, app.close, app.choose, app.where}) SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(app.buttonFont), TRUE);
}

// Sets a button's text only when it changes: setting the same text repaints the button.
void ButtonText(HWND button, const wchar_t* text) {
    wchar_t now[64] = {};
    GetWindowTextW(button, now, 64);
    if (wcscmp(now, text) != 0) SetWindowTextW(button, text);
}

void UpdateButtons(App& app) {
    const bool work = app.haveSurvey && (app.survey.cellsToBake || app.survey.exteriorTomesToBake || app.survey.interiorTomesToBake);
    switch (app.state) {
    case State::Baking:
        ButtonText(app.bake, L"Stop");
        EnableWindow(app.bake, TRUE);
        break;
    case State::Stopping:
        ButtonText(app.bake, L"Stopping...");
        EnableWindow(app.bake, FALSE);
        break;
    default:
        ButtonText(app.bake, L"Bake now");
        EnableWindow(app.bake, app.state == State::Ready && work && !app.lowDisk);
        break;
    }
    ShowWindow(app.choose, app.state == State::NoGame ? SW_SHOW : SW_HIDE);
    ShowWindow(app.where, app.setup.ok ? SW_SHOW : SW_HIDE);
    EnableWindow(app.where, !app.pipe && (app.state == State::Ready || app.state == State::Failed));
}

// Free space on the cache drive against the bake's minimum (pipeline Options::minFreeDiskBytes, iMinFreeDiskMB).
void CheckDisk(App& app) {
    if (!app.setup.ok) return;
    const auto min = app.setup.options.minFreeDiskBytes;
    ULARGE_INTEGER avail{};
    const fs::path drive = app.setup.options.cacheRoot.root_path();
    if (drive.empty() || !GetDiskFreeSpaceExW(drive.c_str(), &avail, nullptr, nullptr)) return;
    app.freeDisk = avail.QuadPart;
    const bool low = min && avail.QuadPart < min;
    if (low != app.lowDisk) {
        app.lowDisk = low;
        if (low) Log().Warn("offline menu: {} MB free on the cache drive, below iMinFreeDiskMB {}: Bake now waits", avail.QuadPart >> 20, min >> 20);
        UpdateButtons(app);
        InvalidateRect(app.wnd, nullptr, FALSE);
    }
}

void StartRun(App& app, bool surveyOnly) {
    auto options = app.setup.options;
    options.surveyOnly = surveyOnly;
    app.pipe = std::make_unique<pipeline::Pipeline>(app.host, options);
    app.surveying = surveyOnly;
    app.progress = {};
    app.phaseSeen.clear();
    app.pipe->Start(pipeline::Request{});
    if (surveyOnly) {
        app.state = State::Checking;
    } else {
        app.state = State::Baking;
        app.ended = Ended::None;
        app.surveyAtBake = app.survey;
        app.bakeStart = app.phaseStart = Clock::now();
        app.etaShown = -1;
        Log().Info("offline menu: bake started");
    }
    UpdateButtons(app);
    InvalidateRect(app.wnd, nullptr, FALSE);
}

void Begin(App& app) {
    app.setup = Prepare(app.args);
    app.haveSurvey = false;
    if (!app.setup.ok) {
        app.state = app.setup.dataMissing ? State::NoGame : (app.setup.nothingToDo ? State::Off : State::Failed);
        app.failure = app.setup.error;
        UpdateButtons(app);
        InvalidateRect(app.wnd, nullptr, FALSE);
        return;
    }
    OpenLog(app);
    for (const auto& note : app.setup.notes) Log().Info("{}", note);
    app.rates = LoadRates(app.setup.options.cacheRoot);
    StartRun(app, true);
}

// Seconds left of the bake running now: the survey's estimate until the run itself shows its pace.
double SecondsLeft(App& app) {
    const auto& s = app.surveyAtBake;
    const double cells = CellSeconds(s, app.rates), tomes = TomeSeconds(s, app.rates, app.setup.tileThreads);
    const auto& g = app.progress;
    const double inPhase = std::chrono::duration<double>(Clock::now() - app.phaseStart).count();
    if (g.phase == "bake" && g.total) {
        const double done = std::min<double>(g.done, g.total);
        const double left = done >= 3 ? inPhase / done * (g.total - done) : cells * (1.0 - done / g.total);
        return left + tomes;
    }
    if (g.phase == "previs" && g.total) {
        double f = std::min<double>(g.done, g.total);
        if (g.tilesTotal) f += static_cast<double>(g.tilesDone) / g.tilesTotal;
        f = std::clamp(f / g.total, 0.0, 1.0);
        return f > 0.1 ? inPhase * (1.0 - f) / f : tomes * (1.0 - f);
    }
    if (g.phase == "done" || g.phase == "failed") return 0;
    return cells + tomes;  // scan, plan, cache
}

void Poll(App& app) {
    ++app.tick;
    if (app.tick % 20 == 1) CheckDisk(app);
    if (!app.pipe) return;
    app.progress = app.pipe->CurrentProgress();
    if (app.progress.phase != app.phaseSeen) {
        app.phaseSeen = app.progress.phase;
        app.phaseStart = Clock::now();
    }
    if (app.state == State::Baking && std::chrono::duration<double>(Clock::now() - app.etaAt).count() >= 1.0) {
        const double left = SecondsLeft(app);
        app.etaShown = app.etaShown < 0 ? left : 0.85 * app.etaShown + 0.15 * left;
        app.etaAt = Clock::now();
    }
    if (!app.pipe->Finished()) return;
    const auto report = app.pipe->Report();
    const bool wasSurvey = app.surveying;
    const bool stopped = app.state == State::Stopping;
    app.pipe.reset();
    if (app.closeWhenFree) {
        DestroyWindow(app.wnd);
        return;
    }
    if (wasSurvey) {
        if (report.ok && report.survey.valid) {
            app.survey = report.survey;
            app.haveSurvey = true;
            app.state = State::Ready;
        } else {
            app.state = State::Failed;
            app.failure = report.error.empty() ? "the check of the load order did not finish" : report.error;
        }
    } else {
        if (report.ok) {
            app.ended = Ended::Done;
            SaveRates(app.setup.options.cacheRoot, app.rates, app.surveyAtBake, report, app.setup.tileThreads);
            app.rates = LoadRates(app.setup.options.cacheRoot);
            Log().Info("offline menu: bake finished, {} cells baked, {} tomes baked, {:.1f} s", report.cellsBaked, report.tomesBaked, report.totalSeconds);
        } else if (stopped) {
            app.ended = Ended::Stopped;
            Log().Info("offline menu: bake stopped by the player");
        } else {
            app.ended = Ended::Failed;
            app.failure = report.error.empty() ? "the bake did not finish" : report.error;
            Log().Warn("offline menu: bake did not finish: {}", app.failure);
        }
        StartRun(app, true);  // what is left now
        return;
    }
    UpdateButtons(app);
    InvalidateRect(app.wnd, nullptr, FALSE);
}

// ---- drawing ----

Gdiplus::Color Rgb(BYTE r, BYTE g, BYTE b, BYTE a = 255) { return Gdiplus::Color(a, r, g, b); }
const Gdiplus::Color kInk = Rgb(0x1F, 0x29, 0x33), kMuted = Rgb(0x5F, 0x6B, 0x7A), kTrack = Rgb(0xE6, 0xE2, 0xD8), kGood = Rgb(0x3C, 0x9A, 0x5F),
                     kMissing = Rgb(0xD9, 0x8A, 0x1E), kAccent = Rgb(0x1E, 0x5A, 0xA8), kError = Rgb(0xB4, 0x2A, 0x2A);

void Text(Gdiplus::Graphics& g, const std::wstring& s, float size, bool bold, const Gdiplus::Color& color, float x, float y, float w = 0,
          Gdiplus::StringAlignment align = Gdiplus::StringAlignmentNear, bool path = false) {
    Gdiplus::FontFamily family(bold ? L"Segoe UI Semibold" : L"Segoe UI");
    Gdiplus::Font font(&family, size * g_app->scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::SolidBrush brush(color);
    Gdiplus::StringFormat format;
    format.SetAlignment(align);
    format.SetTrimming(path ? Gdiplus::StringTrimmingEllipsisPath : Gdiplus::StringTrimmingEllipsisCharacter);
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    const Gdiplus::RectF box(static_cast<float>(Px(x)), static_cast<float>(Px(y)), static_cast<float>(Px(w > 0 ? w : 460)), static_cast<float>(Px(size * 1.7f)));
    g.DrawString(s.c_str(), -1, &font, box, &format, &brush);
}

void RoundRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float d = r * 2;
    path.AddArc(x, y, d, d, 180, 90);
    path.AddArc(x + w - d, y, d, d, 270, 90);
    path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    path.AddArc(x, y + h - d, d, d, 90, 90);
    path.CloseFigure();
}

void Bar(Gdiplus::Graphics& g, float x, float y, float w, float h, double fill, const Gdiplus::Color& color, const Gdiplus::Color& track) {
    const float X = static_cast<float>(Px(x)), Y = static_cast<float>(Px(y)), W = static_cast<float>(Px(w)), H = static_cast<float>(Px(h));
    Gdiplus::GraphicsPath back;
    RoundRect(back, X, Y, W, H, H / 2);
    Gdiplus::SolidBrush trackBrush(track);
    g.FillPath(&trackBrush, &back);
    fill = std::clamp(fill, 0.0, 1.0);
    if (fill <= 0) return;
    const float fw = std::max(H, static_cast<float>(W * fill));
    Gdiplus::GraphicsPath front;
    RoundRect(front, X, Y, fw, H, H / 2);
    Gdiplus::SolidBrush brush(color);
    g.FillPath(&brush, &front);
}

// A moving segment on the track: the check or a phase with no count yet.
void Busy(Gdiplus::Graphics& g, float x, float y, float w, float h, std::uint32_t tick) {
    Bar(g, x, y, w, h, 0, kAccent, kTrack);
    const float span = w * 0.25f, pos = std::fmod(tick * 9.0f, w + span) - span;
    const float left = std::max(x, x + pos), right = std::min(x + w, x + pos + span);
    if (right <= left) return;
    Gdiplus::GraphicsPath seg;
    RoundRect(seg, static_cast<float>(Px(left)), static_cast<float>(Px(y)), static_cast<float>(std::max(Px(h), Px(right - left))), static_cast<float>(Px(h)),
              static_cast<float>(Px(h)) / 2);
    Gdiplus::SolidBrush brush(kAccent);
    g.FillPath(&brush, &seg);
}

// The picture when none sits next to the program: a baking tray with a block of bricks on it, steaming.
void DrawTray(Gdiplus::Graphics& g, float x, float y, float w, float h) {
    const float u = std::min(w, h) / 100.0f;
    const float cx = x + w / 2, cy = y + h / 2 + 8 * u;
    auto P = [&](float px, float py) { return Gdiplus::PointF(static_cast<float>(Px(cx + px * u)), static_cast<float>(Px(cy + py * u))); };
    // The tray: a slanted dark rim with a lighter floor.
    Gdiplus::PointF rim[] = {P(-44, 14), P(30, 14), P(44, 2), P(-30, 2)};
    Gdiplus::SolidBrush rimBrush(Rgb(0x4A, 0x50, 0x58)), floorBrush(Rgb(0x6B, 0x72, 0x7C));
    g.FillPolygon(&rimBrush, rim, 4);
    Gdiplus::PointF floor[] = {P(-38, 11), P(27, 11), P(38, 4), P(-27, 4)};
    g.FillPolygon(&floorBrush, floor, 4);
    // The block: a front face and a top face of bricks.
    const Gdiplus::Color bricks[] = {Rgb(0xA4, 0x4A, 0x2C), Rgb(0x8E, 0x3E, 0x24), Rgb(0xB3, 0x5A, 0x36)};
    Gdiplus::SolidBrush mortar(Rgb(0x5A, 0x2E, 0x1E));
    Gdiplus::PointF front[] = {P(-20, 8), P(10, 8), P(10, -22), P(-20, -22)};
    g.FillPolygon(&mortar, front, 4);
    for (int row = 0; row < 5; ++row) {
        const float top = -22 + row * 6.0f, shift = (row % 2) ? 5.0f : 0.0f;
        for (int col = -1; col < 3; ++col) {
            const float left = std::max(-20.0f, -20 + shift + col * 10.0f + 0.6f), right = std::min(10.0f, -20 + shift + (col + 1) * 10.0f - 0.6f);
            if (right <= left) continue;
            Gdiplus::SolidBrush brick(bricks[(row + col + 3) % 3]);
            Gdiplus::PointF b[] = {P(left, top + 0.6f), P(right, top + 0.6f), P(right, top + 5.4f), P(left, top + 5.4f)};
            g.FillPolygon(&brick, b, 4);
        }
    }
    Gdiplus::PointF side[] = {P(10, 8), P(20, 0), P(20, -30), P(10, -22)};
    Gdiplus::SolidBrush sideBrush(Rgb(0x7A, 0x34, 0x1E));
    g.FillPolygon(&sideBrush, side, 4);
    Gdiplus::PointF top[] = {P(-20, -22), P(10, -22), P(20, -30), P(-10, -30)};
    Gdiplus::SolidBrush topBrush(Rgb(0xC0, 0x66, 0x40));
    g.FillPolygon(&topBrush, top, 4);
    // Steam.
    Gdiplus::Pen steam(Rgb(0xB8, 0xB8, 0xB4), 2.2f * u * g_app->scale);
    steam.SetStartCap(Gdiplus::LineCapRound);
    steam.SetEndCap(Gdiplus::LineCapRound);
    for (const float sx : {-10.0f, 0.0f, 10.0f}) {
        const Gdiplus::PointF curve[] = {P(sx, -36), P(sx + 5, -42), P(sx - 5, -48), P(sx, -54), P(sx + 5, -60), P(sx - 3, -64), P(sx + 1, -68)};
        g.DrawBeziers(&steam, curve, 7);
    }
}

void DrawPicture(App& app, Gdiplus::Graphics& g) {
    const float x = 24, y = 24, w = 320, h = kHeight - 48;
    if (!app.picture) {
        DrawTray(g, x, y, w, h);
        return;
    }
    const float pw = static_cast<float>(app.picture->GetWidth()), ph = static_cast<float>(app.picture->GetHeight());
    const float fit = std::min(w / pw, h / ph);
    const float dw = pw * fit, dh = ph * fit;
    g.DrawImage(app.picture.get(), Gdiplus::RectF(static_cast<float>(Px(x + (w - dw) / 2)), static_cast<float>(Px(y + (h - dh) / 2)), static_cast<float>(Px(dw)),
                                                  static_cast<float>(Px(dh))));
}

void DrawIndicator(Gdiplus::Graphics& g, float y, const wchar_t* label, std::uint32_t part, std::uint32_t whole, const std::wstring& detail, bool known, std::uint32_t tick) {
    constexpr float x = 380, w = 450;
    Text(g, label, 15, false, kInk, x, y);
    if (!known) {
        Text(g, L"...", 24, true, kMuted, x, y - 9, w, Gdiplus::StringAlignmentFar);
        Busy(g, x, y + 30, w, 10, tick);
        return;
    }
    Text(g, Percent(part, whole), 24, true, part ? kMissing : kGood, x, y - 9, w, Gdiplus::StringAlignmentFar);
    // Green for the cells that are fine, amber at the end for the share that is not (never thinner than the bar is high, so a small
    // share still shows).
    double missing = whole ? static_cast<double>(part) / whole : 0.0;
    if (part) missing = std::max(missing, 14.0 / w);
    Bar(g, x, y + 30, w, 10, 1.0, part ? kMissing : kGood, kTrack);
    if (part) Bar(g, x, y + 30, w * (1.0f - static_cast<float>(missing)), 10, 1.0, kGood, kGood);
    Text(g, detail, 13, false, kMuted, x, y + 44, w);
}

void Paint(App& app, HDC dc) {
    RECT rc;
    GetClientRect(app.wnd, &rc);
    Gdiplus::Bitmap back(rc.right, rc.bottom, PixelFormat32bppPARGB);
    Gdiplus::Graphics g(&back);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    Gdiplus::SolidBrush white(Rgb(0xFF, 0xFF, 0xFF));
    g.FillRectangle(&white, 0, 0, rc.right, rc.bottom);
    DrawPicture(app, g);

    constexpr float x = 380, w = 450;
    Text(g, L"Offline Baker", 30, true, kInk, x, 26, w);
    Text(g, L"Bakes the precombines and previs your mods broke, before you play.", 14, false, kMuted, x, 72, w);
    if (app.setup.ok) {
        std::wstring game = WideOf(std::string(RuntimeName(app.setup.game.runtime)));
        for (const auto& [from, to] : {std::pair{L"OG ", L"Fallout 4 "}, std::pair{L"NG ", L"Fallout 4 "}, std::pair{L"AE ", L"Fallout 4 "}, std::pair{L"VR ", L"Fallout 4 VR "}})
            if (game.starts_with(from)) game = to + game.substr(3);
        if (app.haveSurvey && app.survey.plugins) game += std::format(L"  ·  {} plugins", Grouped(app.survey.plugins));
        Text(g, game, 13, false, kMuted, x, 100, w);
    }

    const auto& s = app.survey;
    const bool known = app.haveSurvey;
    if (app.state == State::NoGame || app.state == State::Off || (app.state == State::Failed && !app.setup.ok)) {
        const std::wstring head = app.state == State::NoGame ? L"Fallout 4 was not found from here."
                                  : app.state == State::Off  ? L"Runtime Baker is turned off in its settings."
                                                             : L"Runtime Baker cannot bake here.";
        Text(g, head, 17, true, kInk, x, 160, w);
        if (app.state == State::NoGame) {
            Text(g, L"Choose your Fallout 4 folder, or put this program in", 13, false, kMuted, x, 192, w);
            Text(g, L"Data\\F4SE\\Plugins\\RuntimeBaker.", 13, false, kMuted, x, 214, w);
            Text(g, L"With Mod Organizer 2, add it as an executable and run it from there.", 13, false, kMuted, x, 236, w);
        } else {
            Text(g, WideOf(app.failure), 13, false, app.state == State::Off ? kMuted : kError, x, 192, w);
        }
        Gdiplus::Graphics screen(dc);
        screen.DrawImage(&back, 0, 0);
        return;
    }

    const std::wstring cellsDetail = s.cellsToBake ? std::format(L"{} of {} cells", Grouped(s.cellsToBake), Grouped(s.cellsTotal))
                                     : s.cellsTotal ? std::format(L"All {} cells are fine", Grouped(s.cellsTotal))
                                                    : std::wstring(L"Every cell is baked");
    DrawIndicator(g, 140, L"Cells without working precombines", s.cellsToBake, std::max(s.cellsTotal, s.cellsToBake), cellsDetail, known, app.tick);
    const std::uint32_t tomesLeft = s.exteriorTomesToBake + s.interiorTomesToBake;
    const std::wstring previsDetail = !app.setup.options.previs ? std::wstring(L"Previs is off in the settings, or this game version cannot use ours")
                                      : tomesLeft ? std::format(L"{} cells in {} area{}", Grouped(s.previsCellsToBake), Grouped(tomesLeft), tomesLeft == 1 ? L"" : L"s")
                                                  : std::wstring(L"Every area is baked");
    DrawIndicator(g, 222, L"Cells without working previs", s.previsCellsToBake, std::max(s.cellsTotal, s.previsCellsToBake), previsDetail, known, app.tick);

    // What happens now.
    constexpr float y = 316;
    if (app.state == State::Checking) {
        Text(g, L"Checking your load order...", 17, true, kInk, x, y, w);
        Text(g, app.phaseSeen == "scan" ? L"Reading your plugins" : app.phaseSeen == "plan" ? L"Finding broken cells" : L"Asking the cache what is already baked", 13, false,
             kMuted, x, y + 30, w);
    } else if (app.state == State::Baking || app.state == State::Stopping) {
        const auto& p = app.progress;
        std::wstring what = L"Getting ready";
        double fill = -1;
        if (p.phase == "bake" && p.total) {
            what = std::format(L"Rebuilding precombines  ·  {} of {} cells", Grouped(std::min(p.done + 1, p.total)), Grouped(p.total));
            fill = static_cast<double>(p.done) / p.total;
        } else if (p.phase == "previs" && p.total) {
            what = std::format(L"Baking previs  ·  {} of {} areas", Grouped(std::min(p.done + 1, p.total)), Grouped(p.total));
            fill = (p.done + (p.tilesTotal ? static_cast<double>(p.tilesDone) / p.tilesTotal : 0.0)) / p.total;
        } else if (p.phase == "plan") {
            what = L"Finding broken cells";
        } else if (p.phase == "cache") {
            what = L"Checking what is already baked";
        }
        Text(g, app.state == State::Stopping ? L"Stopping after the current piece..." : what, 17, true, kInk, x, y, w);
        if (fill >= 0) Bar(g, x, y + 34, w, 12, fill, kAccent, kTrack);
        else Busy(g, x, y + 34, w, 12, app.tick);
        if (app.etaShown >= 0 && app.state == State::Baking) Text(g, Duration(app.etaShown) + L" left", 13, false, kMuted, x, y + 54, w);
    } else if (app.state == State::Ready || app.state == State::Failed) {
        const bool work = s.cellsToBake || tomesLeft;
        if (app.ended == Ended::Done && !work) Text(g, L"Done. Your next game start uses all of it.", 17, true, kGood, x, y, w);
        else if (app.ended == Ended::Stopped) Text(g, L"Stopped. What was baked is kept, and Bake now carries on.", 15, true, kInk, x, y, w);
        else if (!work && known) Text(g, L"Nothing to bake. Your load order is ready.", 17, true, kGood, x, y, w);
        else if (known) {
            const double seconds = CellSeconds(s, app.rates) + TomeSeconds(s, app.rates, app.setup.tileThreads);
            Text(g, L"Baking the rest takes " + Duration(seconds) + L".", 17, true, kInk, x, y, w);
            Text(g, std::format(L"Estimated for {} threads on this computer{}.", app.setup.tileThreads, app.rates.measured ? L"" : L" from a typical bake"), 13, false, kMuted,
                 x, y + 30, w);
        }
        float line = y + 52;
        if (app.lowDisk && work) {
            Text(g, L"Not enough free space on the cache drive to bake.", 13, true, kError, x, line, w);
            Text(g, std::format(L"{:.1f} GB free, {:.0f} GB needed. Free some space or change the location.", app.freeDisk / 1073741824.0,
                                app.setup.options.minFreeDiskBytes / 1073741824.0),
                 13, false, kMuted, x, line + 20, w);
            line += 42;
        }
        if (app.state == State::Failed || app.ended == Ended::Failed)
            Text(g, L"The last run did not finish: " + WideOf(app.failure), 13, false, kError, x, line, w);
    }
    if (app.setup.ok) Text(g, L"Cache: " + app.setup.options.cacheRoot.wstring(), 11.5f, false, kMuted, x, kHeight - 82, w, Gdiplus::StringAlignmentNear, true);

    Gdiplus::Graphics screen(dc);
    screen.DrawImage(&back, 0, 0);
}

// ---- window ----

// A folder picker that opens in `start` when that folder exists. Empty when cancelled.
fs::path PickFolder(HWND owner, const wchar_t* title, const fs::path& start) {
    fs::path out;
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return out;
    DWORD flags = 0;
    dialog->GetOptions(&flags);
    dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(title);
    std::error_code e;
    if (!start.empty() && fs::is_directory(start, e)) {
        IShellItem* folder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder);
            folder->Release();
        }
    }
    if (SUCCEEDED(dialog->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                out = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    return out;
}

// The cache location, with the three choices of [Cache] iCacheLocation that the MCM page offers. The choice is saved in the menus'
// file (Data\MCM\Settings\RuntimeBaker.ini), which overrides RuntimeBaker.ini in the game from its next start, and the menu checks the
// load order again against the new folder. What the old folder holds stays there.
void ChooseCacheLocation(App& app) {
    if (!app.setup.ok || app.pipe) return;
    const int current = app.args.cache.empty() ? app.setup.settings.cacheLocation : -1;  // --cache: none of the three
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kBeside = 1, kLocal = 2, kCustom = 3;
    AppendMenuW(menu, MF_STRING | (current == 0 ? MF_CHECKED : 0u), kBeside, L"Beside the game (a Runtime Baker Cache folder)");
    AppendMenuW(menu, MF_STRING | (current == 1 ? MF_CHECKED : 0u), kLocal, L"Local app data");
    AppendMenuW(menu, MF_STRING | (current == 2 ? MF_CHECKED : 0u), kCustom, L"Choose a folder...");
    RECT button{};
    GetWindowRect(app.where, &button);
    const auto pick = static_cast<UINT>(
        TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_BOTTOMALIGN, button.left, button.top, app.wnd, nullptr));
    DestroyMenu(menu);
    if (!pick) return;
    const int location = pick == kBeside ? 0 : pick == kLocal ? 1 : 2;
    fs::path folder;
    if (location == 2) {
        folder = PickFolder(app.wnd, L"Choose where Runtime Baker keeps its baked files", app.setup.options.cacheRoot);
        if (folder.empty()) return;
    }
    const auto root = ResolveCacheRoot(location, folder.wstring(), IsVR(app.setup.game.runtime), app.setup.data);
    if (root.error) {
        MessageBoxW(app.wnd, (L"That folder cannot hold the cache: " + WideOf(root.detail) + L".").c_str(), L"Offline Baker", MB_OK | MB_ICONWARNING);
        return;
    }
    const fs::path old = app.setup.options.cacheRoot;
    std::error_code e;
    const bool same = !old.empty() && fs::equivalent(old, root.path, e);
    if (same && app.args.cache.empty() && location == app.setup.settings.cacheLocation) return;
    std::vector<MenuValue> values{{"iCacheLocation", std::to_string(location)}};
    if (location == 2) values.push_back({"sCacheFolder", Utf8(folder)});
    if (const auto error = SaveMenuSettings(app.setup.menuFile, values)) {
        MessageBoxW(app.wnd, std::format(L"The choice could not be saved in {} (error {}).", app.setup.menuFile.wstring(), error.value()).c_str(), L"Offline Baker",
                    MB_OK | MB_ICONWARNING);
        return;
    }
    Log().Info("offline menu: cache location {} ({}) saved in {}", location, Utf8(root.path), Utf8(app.setup.menuFile));
    app.args.cache.clear();  // the saved choice from now on, as in the game
    if (!same && !old.empty())
        MessageBoxW(app.wnd,
                    (L"Runtime Baker now keeps its baked files in\n" + root.path.wstring() + L"\n\nThe game uses this folder from its next start. What was baked in\n" +
                     old.wstring() + L"\nstays there: delete that folder to free its space.")
                        .c_str(),
                    L"Offline Baker", MB_OK | MB_ICONINFORMATION);
    Begin(app);
}

void ChooseFolder(App& app) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return;
    DWORD flags = 0;
    dialog->GetOptions(&flags);
    dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(L"Choose your Fallout 4 folder");
    if (SUCCEEDED(dialog->Show(app.wnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                const fs::path chosen(path);
                CoTaskMemFree(path);
                app.args.data = IsData(chosen / L"Data") ? chosen / L"Data" : chosen;
                Begin(app);
            }
            item->Release();
        }
    }
    dialog->Release();
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    App& app = *g_app;
    switch (msg) {
    case WM_TIMER:
        Poll(app);
        if (app.pipe || app.state == State::Checking || app.state == State::Baking) InvalidateRect(wnd, nullptr, FALSE);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case kBake:
            if (app.state == State::Baking && app.pipe) {
                app.pipe->Stop();
                app.state = State::Stopping;
                UpdateButtons(app);
            } else if (app.state == State::Ready) {
                StartRun(app, false);
            }
            return 0;
        case kClose: SendMessageW(wnd, WM_CLOSE, 0, 0); return 0;
        case kChoose: ChooseFolder(app); return 0;
        case kWhere: ChooseCacheLocation(app); return 0;
        }
        break;
    case WM_CLOSE:
        if (app.pipe) {
            if (app.state == State::Baking || app.state == State::Stopping) {
                if (MessageBoxW(wnd, L"Stop baking and close? What is baked so far is kept.", L"Offline Baker", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            }
            app.pipe->Stop();
            app.closeWhenFree = true;
            if (app.state == State::Baking) app.state = State::Stopping;
            UpdateButtons(app);
            return 0;
        }
        DestroyWindow(wnd);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(wnd, &ps);
        Paint(app, dc);
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_DPICHANGED: {
        app.scale = HIWORD(wp) / 96.0f;
        const auto* r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(wnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout(app);
        InvalidateRect(wnd, nullptr, FALSE);
        return 0;
    }
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

}  // namespace

int RunMenu(const Args& args) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gdiInput;
    ULONG_PTR gdiToken = 0;
    Gdiplus::GdiplusStartup(&gdiToken, &gdiInput, nullptr);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    int code = 0;
    {
        App app;
        g_app = &app;
        app.args = args;
        LoadPicture(app);
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.lpszClassName = L"RuntimeBakerOfflineMenu";
        RegisterClassExW(&wc);
        // The window's size for the monitor it opens on.
        POINT origin{0, 0};
        const HMONITOR monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        UINT dpiX = 96, dpiY = 96;
        if (HMODULE shcore = LoadLibraryW(L"Shcore.dll")) {
            using GetDpi = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            if (auto fn = reinterpret_cast<GetDpi>(GetProcAddress(shcore, "GetDpiForMonitor"))) fn(monitor, 0, &dpiX, &dpiY);
        }
        app.scale = dpiX / 96.0f;
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;  // repaints leave the buttons alone
        RECT rc{0, 0, Px(kWidth), Px(kHeight)};
        AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpiX);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(monitor, &mi);
        const int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
        const int wx = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2, wy = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2;
        app.wnd = CreateWindowExW(0, wc.lpszClassName, L"Offline Baker", style, wx, wy, ww, wh, nullptr, nullptr, instance, nullptr);
        app.scale = GetDpiForWindow(app.wnd) / 96.0f;
        app.bake = CreateWindowExW(0, L"BUTTON", L"Bake now", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 10, 10, app.wnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBake)), instance, nullptr);
        app.close = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 10, 10, app.wnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kClose)), instance, nullptr);
        app.choose = CreateWindowExW(0, L"BUTTON", L"Choose Fallout 4 folder...", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 10, 10, app.wnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kChoose)), instance, nullptr);
        app.where = CreateWindowExW(0, L"BUTTON", L"Cache location...", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 10, 10, app.wnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kWhere)), instance, nullptr);
        Layout(app);
        ShowWindow(app.wnd, SW_SHOWNORMAL);
        UpdateWindow(app.wnd);
        SetTimer(app.wnd, kTimer, 50, nullptr);
        Begin(app);
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(app.wnd, &m)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }
        code = app.ended == Ended::Failed ? 1 : 0;
        app.picture.reset();
        if (app.buttonFont) DeleteObject(app.buttonFont);
        if (app.logOpen) Log().Close();
        g_app = nullptr;
    }
    Gdiplus::GdiplusShutdown(gdiToken);
    if (SUCCEEDED(com)) CoUninitialize();
    return code;
}

}  // namespace fobj::offline
