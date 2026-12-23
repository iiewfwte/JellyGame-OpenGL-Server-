#include "AndroidProfiler.h"
#include "TouchGameUi.h"
#include "ClientSessionController.h"
#include "HostInApp.h"
#include "OnlineGame.h"
#include "WorldView.h"
#include "AndroidPerformancePolicy.h"
#include "AndroidContentSource.h"
#include "SdlGpuWorldRenderer.h"
#include "GameAudio.h"
#include "WorldReplay.h"
#include "TouchControls.h"
#include "GameSimulation.h"
#include "UserFiles.h"

#include <SDL3/SDL_main.h>
#include <jni.h>

#include <atomic>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

namespace {
std::atomic_bool platformAudioFocus{false};
std::atomic_bool platformBack{false};
std::atomic_int platformGraphics{StageTen::GraphicsSettings{}.Packed()};
std::atomic_int platformThermalStatus{-1};
constexpr Uint32 graphicsOptionsMessage = 0x8001;
constexpr Uint32 effectiveFrameRateMessage = 0x8002;

struct HudInsets {
    int width = 0, height = 0;
    int left = 0, top = 0, right = 0, bottom = 0;
};

std::mutex hudInsetsMutex;
HudInsets platformHudInsets;

class AppLifecycle {
public:
    AppLifecycle()
    {
        if (!SDL_AddEventWatch(Observe, this)) {
            throw std::runtime_error(SDL_GetError());
        }
    }

    ~AppLifecycle() { SDL_RemoveEventWatch(Observe, this); }

    AppLifecycle(const AppLifecycle&) = delete;
    AppLifecycle& operator=(const AppLifecycle&) = delete;

    std::atomic_bool active{true};
    std::atomic_bool terminating{false};
    std::atomic_uint generation{0};
    std::atomic<Uint64> inputSince{0};

private:
    static bool SDLCALL Observe(void* userdata, SDL_Event* event)
    {
        auto& lifecycle = *static_cast<AppLifecycle*>(userdata);
        switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            lifecycle.active.store(false);
            lifecycle.generation.fetch_add(1);
            SDL_Log("STAGE7 background");
            break;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            lifecycle.inputSince.store(event->common.timestamp);
            lifecycle.active.store(true);
            lifecycle.generation.fetch_add(1);
            SDL_Log("STAGE7 foreground");
            break;
        case SDL_EVENT_TERMINATING:
            lifecycle.terminating.store(true);
            break;
        default:
            break;
        }
        return true;
    }
};

StageTen::ScreenLayout ReadLayout(SDL_Window* window)
{
    int width = 0, height = 0;
    SDL_GetWindowSize(window, &width, &height);
    const glm::vec2 logical(std::max(1, width), std::max(1, height));
    std::optional<CanvasViewport> hudSafe;
    {
        std::lock_guard<std::mutex> lock(hudInsetsMutex);
        const auto& hud = platformHudInsets;
        if (hud.width == width && hud.height == height && width > 0 && height > 0) {
            hudSafe = CanvasViewport{{hud.left, hud.top}, {width - hud.left - hud.right, height - hud.top - hud.bottom}};
        }
    }
    SDL_Rect safe{};
    if (!SDL_GetWindowSafeArea(window, &safe) || safe.w <= 0 || safe.h <= 0) {
        return StageTen::ScreenLayout::Make(logical, {{}, logical}, hudSafe);
    }
    return StageTen::ScreenLayout::Make(logical, {{safe.x, safe.y}, {safe.w, safe.h}}, hudSafe);
}

double Now()
{
    return static_cast<double>(SDL_GetTicksNS()) / 1'000'000'000;
}

void RunReplay(const StageAsset::ContentSource& content, const StageAsset::Json& play,
    const std::filesystem::path& userDirectory)
{
    SDL_Log("STAGE9 replay started");
    try {
        std::ofstream trace(userDirectory / "stage9-replay.csv", std::ios::binary | std::ios::trunc);
        if (!trace) {
            throw std::runtime_error("Could not open stage9-replay.csv");
        }
        StageNine::RunReplay(content, play, trace);
        trace.close();
        if (!trace) {
            throw std::runtime_error("Could not write stage9-replay.csv");
        }
        SDL_Log("STAGE9 replay complete file=stage9-replay.csv");
    } catch (const std::exception& error) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "STAGE9 replay failed: %s", error.what());
    }
}
}

extern "C" JNIEXPORT void JNICALL Java_com_jellygame_stage7_JellyGameActivity_updateAudioFocus(
    JNIEnv*, jclass, jboolean focused)
{
    platformAudioFocus.store(focused == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_jellygame_stage7_JellyGameActivity_updateHudInsets(
    JNIEnv*, jclass, jint width, jint height, jint left, jint top, jint right, jint bottom)
{
    std::lock_guard<std::mutex> lock(hudInsetsMutex);
    platformHudInsets = {width, height, left, top, right, bottom};
}

extern "C" JNIEXPORT void JNICALL Java_com_jellygame_stage7_JellyGameActivity_enqueueBack(JNIEnv*, jclass)
{
    platformBack.store(true);
}

extern "C" JNIEXPORT void JNICALL Java_com_jellygame_stage7_JellyGameActivity_updateGraphicsSettings(
    JNIEnv*, jclass, jint scalePercent, jint frameLimit, jboolean automatic)
{
    platformGraphics.store(StageTen::GraphicsSettings::FromValues(scalePercent, frameLimit).Packed(automatic == JNI_TRUE));
}

extern "C" JNIEXPORT void JNICALL Java_com_jellygame_stage7_JellyGameActivity_updateThermalStatus(
    JNIEnv*, jclass, jint status)
{
    platformThermalStatus.store(status);
}

int main(int, char**)
{
    const double appStart = ProfileNow();
    AndroidProfiler profiler(appStart);
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "STAGE10 SDL init failed: %s", SDL_GetError());
        return 1;
    }

    int exitCode = 0;
    try {
        AppLifecycle lifecycle;
        const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
            SDL_CreateWindow("JellyGame Android", 1280, 720, SDL_WINDOW_FULLSCREEN), SDL_DestroyWindow);
        if (!window) {
            throw std::runtime_error(SDL_GetError());
        }
        const double platformReady = ProfileNow();

        const auto content = AndroidContent();
        const auto play = content.ReadJson("play.json");
        const auto presentation = content.ReadJson("presentation.json");
        const double manifestsReady = ProfileNow();
        const std::unique_ptr<char, decltype(&SDL_free)> prefPath(SDL_GetPrefPath("JellyGame", "OpenGL"), SDL_free);
        if (!prefPath) {
            throw std::runtime_error(SDL_GetError());
        }
        const auto userDirectory = std::filesystem::u8path(prefPath.get());
        profiler.Open(userDirectory);
        profiler.Stage("platform", platformReady - appStart);
        profiler.Stage("manifests", manifestsReady - platformReady);
        const UserFiles userFiles(userDirectory);
        std::ofstream report(userFiles.RuntimeLog(), std::ios::trunc);
        report << "sequence,event,value\n";
        std::size_t sequence = 0;
        const auto reportEvent = [&](std::string_view event, std::size_t value) {
            if (report.is_open()) {
                report << ++sequence << ',' << event << ',' << value << '\n';
                report.flush();
                if (!report) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Could not write the game event log.");
                    report.close();
                }
            }
            if (event.substr(0, 3) == "Ui." || event == "SessionStarted" || event == "SuccessResult" ||
                event == "FailureResult" || event == "FailureAnimationStarted" || event == "JellyAbsorbed" ||
                event == "GrowthStarted" || event == "GrowthFinished" || event == "ShrinkStarted" ||
                event == "ShrinkFinished" || event == "Jump" || event == "Paused" || event == "Resumed") {
                SDL_Log("STAGE10 event %.*s value=%zu", static_cast<int>(event.size()), event.data(), value);
            }
        };
        const double audioAndUiStart = ProfileNow();
        const bool muted = std::filesystem::exists(userDirectory / "mute-test-audio");
        StageFive::Audio audio(content, presentation.at("clips"), false, muted);
        bool audioSuspended = !platformAudioFocus.load();
        audio.SetSuspended(audioSuspended);
        TouchGameUi ui(presentation, play, audio, userFiles, reportEvent);
        const auto initialVolumes = userFiles.ReadVolumes();
        profiler.Stage("audio_and_ui", ProfileNow() - audioAndUiStart);
        // The first test round uses the same seed as the Windows reference capture.
        const std::uint32_t seed = muted ? 47u : static_cast<std::uint32_t>(SDL_GetTicksNS()) + 1u;
        StageFive::ClientSessionController sessions(play);
        StageFive::OnlineGame online(sessions, content, StageFive::HostInApp(content));
        std::optional<StageFive::SnapshotPlayback> playback;
        const auto recording = userDirectory / "core-playback.json";
        if (std::filesystem::exists(recording)) {
            playback.emplace(StageAsset::ReadJson(recording), play);
        } else {
            ui.SyncOnline(online.panel, play.at("font"));
        }
        const auto prepareSimulation = [&] {
            if (sessions.GetOffline() || playback) {
                return;
            }
            const auto start = ProfileNow();
            ProfileCapture capture;
            {
                const ProfileScope profile(ProfilePhase::WorldCreate);
                sessions.StartOffline(content, seed, [&](std::string_view event, std::size_t value) {
                    reportEvent(event, value);
                    ui.HandleEvent(event, value);
                });
            }
            profiler.Stage("initial_world", ProfileNow() - start);
            profiler.StageDetails("first_game_world", capture.measurements);
        };
        SDL_Log("STAGE10 init sdk=%d layers=%zu clips=%zu testMuted=%d volume=%.3f/%.3f",
            SDL_GetAndroidSDKVersion(), presentation.at("layers").size(), presentation.at("clips").size(), muted,
            initialVolumes[0], initialVolumes[1]);
        SdlGpuWorldRenderer renderer;
        const double rendererStart = ProfileNow();
        {
            ProfileCapture capture;
            renderer.Initialize(window.get(), content, play);
            profiler.Stage("renderer_init", ProfileNow() - rendererStart);
            profiler.StageDetails("renderer_init", capture.measurements);
        }

        StageTen::TouchControls controls;
        auto windowLayout = ReadLayout(window.get());
        auto layout = windowLayout;
        std::optional<std::uint64_t> uiFinger;
        glm::vec2 pointer{};
        PlatformFrame clock;
        bool running = true, focused = true, needsFrameLog = true;
        bool suspended = false;
        bool movingStick = false;
        std::optional<int> profileScale;
        StageTen::FrameLimiter frameLimiter;
        StageTen::AndroidPerformancePolicy performance;
        int preferredGraphics = 0, appliedGraphics = 0, surfaceFrameRate = 0;
        int lastThermalStatus = -1;
        bool graphicsOptionsVisible = false;
        bool hasPlayedRound = false;
        bool worldGraphicsPrepared = false;
        unsigned int inputGeneration = lifecycle.generation.load();
        std::vector<SDL_Event> inputs;
        clock.Reset(Now());

        const auto synchronizeAudio = [&](bool inactive) {
            const bool pause = inactive || !platformAudioFocus.load();
            if (audioSuspended != pause) {
                audio.SetSuspended(pause);
                audioSuspended = pause;
            }
        };

        const auto clearInput = [&] {
            controls.Reset();
            uiFinger.reset();
            ui.ResetInput();
        };
        const auto applyLayout = [&] {
            layout = windowLayout;
            const auto screen = ui.GetScreen();
            const bool showGraphicsOptions = screen == StageFive::Screen::Settings ||
                screen == StageFive::Screen::TitleAudio;
            if (showGraphicsOptions != graphicsOptionsVisible &&
                    SDL_SendAndroidMessage(graphicsOptionsMessage, showGraphicsOptions)) {
                graphicsOptionsVisible = showGraphicsOptions;
            }
            if (screen < StageFive::Screen::GameLoading || screen == StageFive::Screen::Online) {
                layout.ui = layout.CenteredPanelViewport();
            } else if (screen == StageFive::Screen::Settings || screen == StageFive::Screen::GameAudio ||
                    screen == StageFive::Screen::Result) {
                layout.ui = layout.CenteredGamePanelViewport();
            }
            controls.SetOffsets(layout.HudOffset(StageTen::HudAnchor::BottomLeft),
                layout.HudOffset(StageTen::HudAnchor::BottomRight));
        };
        const auto processCommand = [&](StageFive::Command command) {
            if (command == StageFive::Command::Exit) {
                running = false;
            } else if (command == StageFive::Command::Restart) {
                prepareSimulation();
                if (playback) {
                    playback->Restart();
                } else if (hasPlayedRound) {
                    const double restartStart = ProfileNow();
                    ProfileCapture capture;
                    sessions.GetOffline()->client.Restart();
                    profiler.Stage("world_rebuild", ProfileNow() - restartStart);
                    profiler.StageDetails("retry_world", capture.measurements);
                }
                hasPlayedRound = true;
                clock.Reset(Now());
                needsFrameLog = true;
            } else if (command == StageFive::Command::Title) {
                clock.Reset(Now());
                needsFrameLog = true;
            }
        };
        const auto updateUi = [&](const ScreenInput& input, double seconds) {
            const auto before = ui.GetScreen();
            const auto* offline = sessions.GetOffline();
            const bool failing = offline && offline->game.GetSession().GetState().outcome == StageTwo::Outcome::Failing;
            auto uiInput = input;
            if (before == StageFive::Screen::Game) {
                uiInput.point -= layout.HudOffset(StageTen::HudAnchor::TopRight);
            }
            const auto command = ui.Update(uiInput, seconds, failing);
            if (before != StageFive::Screen::GameLoading && ui.GetScreen() == StageFive::Screen::GameLoading) {
                profiler.BeginLoading(ProfileNow());
            }
            processCommand(command);
            if (before != ui.GetScreen()) {
                profiler.ResetFrame();
                clearInput();
                applyLayout();
                needsFrameLog = true;
            }
        };
        const auto press = [&](std::uint64_t finger, glm::vec2 point) {
            if (ui.AcceptsGameInput() && controls.Press(finger, point)) {
                return;
            }
            const auto screen = ui.GetScreen();
            if (screen == StageFive::Screen::Game) {
                if (!ui.HitsHudButton(point - layout.HudOffset(StageTen::HudAnchor::TopRight))) {
                    return;
                }
            } else if (screen != StageFive::Screen::Title && screen != StageFive::Screen::Prologue &&
                (point.x < 0 || point.x > 1 || point.y < 0 || point.y > 1)) {
                return;
            }
            if (!uiFinger) {
                uiFinger = finger;
                pointer = point;
                updateUi(ScreenInput{pointer, true, false, false, true, focused}, 0);
            }
        };
        const auto drag = [&](std::uint64_t finger, glm::vec2 point) {
            controls.Move(finger, point);
            if (uiFinger == finger) {
                pointer = point;
                updateUi(ScreenInput{pointer, false, false, false, true, focused}, 0);
            }
        };
        const auto release = [&](std::uint64_t finger, glm::vec2 point, bool cancelled) {
            controls.Release(finger, cancelled);
            if (uiFinger == finger) {
                uiFinger.reset();
                pointer = point;
                if (cancelled) {
                    ui.ResetInput();
                } else {
                    updateUi(ScreenInput{pointer, false, false, false, false, focused}, 0);
                }
            }
        };

        while (running && !lifecycle.terminating.load()) {
            const auto graphics = platformGraphics.load();
            const bool preferenceChanged = graphics != preferredGraphics;
            const bool automatic = StageTen::GraphicsSettings::Automatic(graphics);
            if (preferenceChanged) {
                performance.SetPreference(StageTen::GraphicsSettings::FromPacked(graphics), automatic);
                profileScale.reset();
                preferredGraphics = graphics;
            }
            const auto thermalStatus = platformThermalStatus.load();
            performance.ApplyThermalStatus(thermalStatus);
            const auto settings = performance.Applied();
            if (preferenceChanged || settings.Packed() != appliedGraphics || thermalStatus != lastThermalStatus) {
                if (settings.Packed() != appliedGraphics) {
                    frameLimiter.Reset();
                    profiler.ResetFrame();
                    appliedGraphics = settings.Packed();
                }
                SDL_Log("STAGE10 graphics settings scale=%d fps=%d preferred=%d thermal=%d automatic=%d",
                    settings.scalePercent, settings.frameLimit, StageTen::GraphicsSettings::FromPacked(graphics).Packed(),
                    thermalStatus, automatic);
                lastThermalStatus = thermalStatus;
            }
            if (surfaceFrameRate != settings.frameLimit &&
                SDL_SendAndroidMessage(effectiveFrameRateMessage, settings.frameLimit)) {
                surfaceFrameRate = settings.frameLimit;
            }
            const auto wait = frameLimiter.Remaining(SDL_GetTicksNS());
            if (wait > 0) {
                SDL_DelayNS(wait);
            }
            frameLimiter.BeginFrame(SDL_GetTicksNS(), settings);
            profiler.BeginFrame();
            inputs.clear();
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                switch (event.type) {
                case SDL_EVENT_QUIT:
                    running = false;
                    break;
                case SDL_EVENT_WINDOW_FOCUS_LOST:
                    focused = false;
                    inputs.clear();
                    clearInput();
                    break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:
                    focused = true;
                    inputs.clear();
                    clearInput();
                    clock.Reset(Now());
                    needsFrameLog = true;
                    break;
                case SDL_EVENT_WINDOW_RESIZED:
                case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
                    inputs.clear();
                    clearInput();
                    needsFrameLog = true;
                    break;
                case SDL_EVENT_FINGER_DOWN:
                case SDL_EVENT_FINGER_MOTION:
                case SDL_EVENT_FINGER_UP:
                case SDL_EVENT_FINGER_CANCELED:
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                case SDL_EVENT_MOUSE_BUTTON_UP:
                case SDL_EVENT_MOUSE_MOTION:
                case SDL_EVENT_KEY_DOWN:
                    inputs.push_back(event);
                    break;
                default:
                    break;
                }
            }

            auto* game = sessions.GetOffline() ? &sessions.GetOffline()->game : nullptr;
            const auto eventGeneration = lifecycle.generation.load();
            const bool active = lifecycle.active.load();
            const bool nowSuspended = !active || !focused;
            if (inputGeneration != eventGeneration) {
                // Android may replace the native window surface while the app is backgrounded.
                renderer.ReleasePresentationSurface();
            }
            if (inputGeneration != eventGeneration || suspended != nowSuspended) {
                if (online.panel.active && (!active || inputGeneration != eventGeneration)) {
                    online.Background();
                    ui.SyncOnline(online.panel, play.at("font"));
                }
                profiler.ResetFrame();
                inputGeneration = eventGeneration;
                clearInput();
                suspended = nowSuspended;
                clock.Reset(Now());
                needsFrameLog = true;
                SDL_Log("STAGE10 lifecycle active=%d fixed=%zu paused=%d timer=%.3f", !suspended,
                    game ? game->GetFixedSteps() : std::size_t{0}, !game || game->IsPaused(),
                    game ? game->GetSession().GetState().remaining : 0.0);
            }
            synchronizeAudio(suspended);
            if (!running) {
                break;
            }
            if (suspended) {
                // A system overlay can take window focus without backgrounding the app.
                if (active && online.panel.active) {
                    online.UpdateUnfocused(std::chrono::steady_clock::now(), worldGraphicsPrepared);
                    ui.SyncOnline(online.panel, play.at("font"));
                }
                frameLimiter.Reset();
                performance.ResetMeasurements();
                platformBack.store(false);
                SDL_Delay(16);
                continue;
            }

            windowLayout = ReadLayout(window.get());
            applyLayout();
            const auto touchPoint = [&](const SDL_TouchFingerEvent& finger) {
                return layout.ui.ToCanvas(glm::vec2(finger.x, finger.y) * layout.surfaceSize);
            };
            const auto mousePoint = [&](float x, float y) { return layout.ui.ToCanvas({x, y}); };
            constexpr std::uint64_t mouseFinger = std::numeric_limits<std::uint64_t>::max();
            StageTwo::Input input;
            bool replay = false, verifyAudio = false, capture = false;
            if (platformBack.exchange(false)) {
                SDL_Log("STAGE10 system back");
                updateUi(ScreenInput{pointer, false, true, false, uiFinger.has_value(), focused}, 0);
            }
            for (const auto& change : inputs) {
                if (!running || change.common.timestamp < lifecycle.inputSince.load()) {
                    continue;
                }
                switch (change.type) {
                case SDL_EVENT_FINGER_DOWN:
                    press(change.tfinger.fingerID, touchPoint(change.tfinger));
                    break;
                case SDL_EVENT_FINGER_MOTION: {
                    const auto& finger = change.tfinger;
                    const auto point = touchPoint(finger);
                    if (StageTen::ScreenLayout::IsTouchOnSurface({finger.x, finger.y})) {
                        drag(finger.fingerID, point);
                    } else {
                        release(finger.fingerID, point, true);
                    }
                    break;
                }
                case SDL_EVENT_FINGER_UP:
                case SDL_EVENT_FINGER_CANCELED:
                    release(change.tfinger.fingerID, touchPoint(change.tfinger),
                        change.type == SDL_EVENT_FINGER_CANCELED);
                    break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    if (change.button.button == SDL_BUTTON_LEFT) {
                        press(mouseFinger, mousePoint(change.button.x, change.button.y));
                    }
                    break;
                case SDL_EVENT_MOUSE_BUTTON_UP:
                    if (change.button.button == SDL_BUTTON_LEFT) {
                        release(mouseFinger, mousePoint(change.button.x, change.button.y), false);
                    }
                    break;
                case SDL_EVENT_MOUSE_MOTION:
                    drag(mouseFinger, mousePoint(change.motion.x, change.motion.y));
                    break;
                case SDL_EVENT_KEY_DOWN:
                    if (change.key.repeat) {
                        break;
                    }
                    if (JELLYGAME_PROFILE_DETAILS && change.key.key == SDLK_F10) {
                        profileScale = profileScale.value_or(settings.scalePercent) == 60 ? 80 : 60;
#if JELLYGAME_PROFILE_DETAILS && __ANDROID_API__ >= 29
                        if (ATrace_isEnabled()) {
                            ATrace_setCounter("world_render_scale_percent", *profileScale);
                        }
#endif
                        profiler.ResetFrame();
                        break;
                    }
                    if (change.key.key == SDLK_Y) {
                        replay = true;
                    } else if (change.key.key == SDLK_F6) {
                        verifyAudio = true;
                    } else if (change.key.key == SDLK_F9) {
                        capture = true;
                    } else if (change.key.key == SDLK_F7 && muted && game && ui.PlaysGame()) {
                        // Exercise the real failure callback and result screen without waiting for the full timer.
                        game->GetSession().Update(game->GetSession().GetState().remaining, {});
                    } else if (change.key.key == SDLK_F8 && muted && game && ui.PlaysGame()) {
                        // Use the same match override and physical scale as the Windows checkpoint.
                        game->PlaceAtScale();
                        input.commands.setTarget = true;
                    } else {
                        const bool back = change.key.key == SDLK_AC_BACK || change.key.key == SDLK_ESCAPE;
                        const bool menu = change.key.key == SDLK_TAB || change.key.key == SDLK_P;
                        updateUi(ScreenInput{pointer, !back && !menu, back, menu, uiFinger.has_value(), focused}, 0);
                        input.jump |= change.key.key == SDLK_SPACE;
                    }
                    break;
                default:
                    break;
                }
            }
            if (!running || !lifecycle.active.load() || inputGeneration != lifecycle.generation.load()) {
                profiler.ResetFrame();
                continue;
            }
            if (capture) {
                renderer.RequestCapture(userDirectory / "stage10-capture.png");
            }
            if (replay || verifyAudio) {
                profiler.ResetFrame();
                synchronizeAudio(true);
                if (replay) {
                    RunReplay(content, play, userDirectory);
                }
                if (verifyAudio) {
                    StageFive::Audio::Verify(content, presentation.at("clips"));
                    SDL_Log("STAGE10 audio verification complete clips=%zu", presentation.at("clips").size());
                }
                synchronizeAudio(!focused || !lifecycle.active.load());
                clearInput();
                clock.Reset(Now());
                continue;
            }

            const auto seconds = std::clamp(clock.Sample(Now()), 0.0, 0.25);
            updateUi(ScreenInput{pointer, false, false, false, uiFinger.has_value(), focused}, seconds);
            if (!running) {
                break;
            }
            const bool accept = ui.AcceptsGameInput();
            const auto keys = SDL_GetKeyboardState(nullptr);
            input.axes = controls.Axes();
            const bool stick = input.axes != glm::vec2(0);
            if (movingStick != stick) {
                movingStick = stick;
                const auto player = game ? game->GetPlayer().GetPosition() : glm::vec3(0);
                SDL_Log("STAGE10 stick active=%d player=%.4f,%.4f,%.4f", stick, player.x, player.y, player.z);
            }
            if (input.axes == glm::vec2(0) && accept) {
                input.axes = {static_cast<float>(static_cast<int>(keys[SDL_SCANCODE_D] || keys[SDL_SCANCODE_RIGHT]) -
                    static_cast<int>(keys[SDL_SCANCODE_A] || keys[SDL_SCANCODE_LEFT])),
                    static_cast<float>(static_cast<int>(keys[SDL_SCANCODE_W] || keys[SDL_SCANCODE_UP]) -
                    static_cast<int>(keys[SDL_SCANCODE_S] || keys[SDL_SCANCODE_DOWN]))};
            }
            if (controls.TakeJump()) {
                input.jump = true;
                SDL_Log("STAGE10 touch jump moving=%d axes=%.3f,%.3f", stick, input.axes.x, input.axes.y);
            }
            if (!playback && (online.panel.active || !online.panel.action.empty())) {
                const auto before = ui.GetScreen();
                hasPlayedRound = false;
                online.Update(std::chrono::steady_clock::now(), accept ? input : StageTwo::Input{},
                    worldGraphicsPrepared, [&](std::string_view event, std::size_t value) {
                        reportEvent(event, value);
                        ui.HandleEvent(event, value);
                    });
                ui.SyncOnline(online.panel, play.at("font"));
                if (before != ui.GetScreen()) {
                    clearInput();
                    applyLayout();
                    needsFrameLog = true;
                }
            }
            // Both loading and a role change can replace the simulation during this frame.
            auto* offline = sessions.GetOffline();
            game = offline ? &offline->game : nullptr;
            auto* session = offline ? &offline->client : nullptr;
            const bool profileFrame = game && profiler.Collecting() && ui.PlaysGame() && !capture;
            const ProfileCapture frameCapture(profileFrame);
            const CpuWorkFrame cpuWorkFrame(game && ui.PlaysGame() && accept && !capture);
            const double gameStart = profileFrame ? ProfileNow() : 0;
            const auto stepsBefore = profileFrame ? game->GetFixedSteps() : 0;
            const bool showWorld = ui.HasWorld();
            if (session) {
                session->Advance(ui.GetScreen(), accept, showWorld, seconds, input, settings.frameLimit == 30);
            }
            const double gameMs = profileFrame ? (ProfileNow() - gameStart) * 1000 : 0;

            if (session) {
                sessions.RefreshOfflineView();
            } else if (playback && showWorld && ui.PlaysGame()) {
                playback->Advance(seconds);
            }
            const auto& world = playback ? playback->View() : sessions.GetWorldView();
            const auto& status = world.player.status;
            const auto result = session ? session->ReadFrame(ui.GetScreen()) : StageFive::GameClientFrame{};
            if (result.resultStars) {
                clearInput();
                ui.ShowResult(*result.resultStars);
                applyLayout();
                needsFrameLog = true;
            }
            if (online.panel.playing) {
                audio.SetFootsteps(world.player.motion == StageTwo::MoveMode::Move, world.player.steppingMilk);
            } else {
                audio.SetFootsteps(result.footsteps, result.steppingMilk);
            }
            const auto player = world.player.position;
            const bool goalReached = showWorld && world.player.goalReached;
            const double renderStart = profileFrame ? ProfileNow() : 0;
            const auto sprites = [&] {
                const ProfileScope profile(ProfilePhase::UiPrepare);
                const auto uiProjection = showWorld ?
                    layout.WorldToUiClip() * renderer.ViewProjection(world, layout.WorldAspect()) : glm::mat4(1);
                return ui.Draw(status, controls.Axes(), controls.JumpHeld(), goalReached, uiProjection, player);
            }();
            double swapWaitMs = 0;
            const auto worldScalePercent = profileScale.value_or(settings.scalePercent);
            const bool presented = renderer.Render(showWorld ? &world : nullptr, sprites, layout,
                ui.ShowsMinimap(), static_cast<float>(seconds), profileFrame ? &swapWaitMs : nullptr, worldScalePercent);
            const double submitted = ProfileNow();
            const bool playing = ui.PlaysGame();
            if (presented) {
                profiler.Presented(playing, submitted);
            }
            if (presented && playing && !capture && !profileScale) {
                performance.ObserveFrame(seconds, thermalStatus);
            } else {
                performance.ResetMeasurements();
            }
            if (presented && (ui.GetScreen() == StageFive::Screen::GameLoading || online.panel.loading) &&
                !worldGraphicsPrepared) {
                if (!online.panel.loading) {
                    prepareSimulation();
                }
                const double prepareStart = ProfileNow();
                ProfileCapture capture;
                try {
                    renderer.PrepareWorld();
                } catch (const std::exception&) {
                    if (!online.panel.loading) {
                        throw;
                    }
                    online.LoadFailed();
                    continue;
                }
                worldGraphicsPrepared = true;
                profiler.Stage("world_graphics", ProfileNow() - prepareStart);
                profiler.StageDetails("world_graphics", capture.measurements);
                clock.Reset(Now());
            }
            if (presented && profileFrame && playing) {
                const double renderCpuMs = std::max(0.0, (submitted - renderStart) * 1000 - swapWaitMs);
                profiler.EndFrame(gameMs, renderCpuMs, swapWaitMs, game->GetFixedSteps() - stepsBefore,
                    frameCapture.measurements, worldScalePercent == 60 ? "play_60" :
                        (worldScalePercent == 100 ? "play_100" : "play_80"));
            } else {
                profiler.ResetFrame();
            }
            profiler.Publish(playing, submitted);
            if (presented && needsFrameLog) {
                SDL_Log("STAGE10 frame screen=%d world=%d minimap=%d sprites=%zu fixed=%zu "
                    "canvas=%.0fx%.0f:%.1f,%.1f,%.1f,%.1f player=%.4f,%.4f,%.4f safe=%.1f,%.1f,%.1f,%.1f",
                    static_cast<int>(ui.GetScreen()), ui.HasWorld(), ui.ShowsMinimap(), sprites.size(),
                    game ? game->GetFixedSteps() : std::size_t{0},
                    layout.surfaceSize.x, layout.surfaceSize.y, layout.ui.origin.x, layout.ui.origin.y,
                    layout.ui.size.x, layout.ui.size.y, player.x, player.y, player.z,
                    layout.safe.origin.x, layout.safe.origin.y, layout.safe.size.x, layout.safe.size.y);
                needsFrameLog = false;
            }
        }
        const auto* offline = sessions.GetOffline();
        SDL_Log("STAGE10 session released seed=%u", offline ? offline->client.Seed() : seed);
    } catch (const std::exception& error) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "STAGE10 failed: %s", error.what());
        exitCode = 1;
    }
    SDL_Quit();
    SDL_Log("STAGE10 exit code=%d", exitCode);
    return exitCode;
}
