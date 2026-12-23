#include "WindowsGameClient.h"
#include "WorldView.h"
#include "HostReplay.h"

#include "GlfwPlayPlatform.h"
#include "OpenGlResources.h"
#include "PlayerVisualMotion.h"
#include "ClientSessionController.h"
#ifdef JELLYGAME_MULTIPLAYER
#include "OnlineGame.h"
#endif
#ifdef JELLYGAME_HOSTING
#include "HostInApp.h"
#endif
#include "GameScenarioChecks.h"
#include "OpenGlWorldRenderer.h"
#include "OpenGlUiRenderer.h"
#include "GameSimulation.h"
#include "WorldScenarioChecks.h"
#include "UnitySpace.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <map>
#include <string>
#include <string_view>

namespace {
using namespace StageRender;
using namespace StageTwo;

struct PlayGraphics {
    IWICImagingFactory* images;
    fs::path root;
    bool simpleMaterials;
    std::map<std::string, std::shared_ptr<MeshBuffer>> meshes;
    std::map<std::string, std::shared_ptr<Texture>> textures;

    std::shared_ptr<MeshBuffer> GetMesh(const std::string& file, const std::string& id)
    {
        auto& entry = meshes[file];
        if (!entry) {
            entry = std::make_shared<MeshBuffer>(ContentSource(root).LoadGeometry(fs::u8path(file), id));
        }
        return entry;
    }

    Draw LoadDraw(const Json& source)
    {
        Draw result;
        result.model = ModelMatrix(source.at("localToWorld"));
        const std::string id = source.at("id");
        result.mesh = GetMesh(source.at("meshFile"), id);
        if (!simpleMaterials) {
            return result;
        }
        for (const auto& item : source.at("materials")) {
            auto& material = result.materials.emplace_back();
            material.color = Color(item.at("color"));
            material.scale = Vec2(item.at("scale"));
            material.offset = Vec2(item.at("offset"));
            const std::string file = item.at("textureFile");
            if (!file.empty()) {
                auto& entry = textures[file];
                if (!entry) {
                    try {
                        entry = LoadTexture(images, root / fs::u8path(file), item.at("srgb"),
                            item.at("filter") == "Point", WrapMode(item.at("wrapU")), WrapMode(item.at("wrapV")));
                    } catch (const std::exception& error) {
                        throw std::runtime_error(id + ": " + error.what());
                    }
                }
                material.texture = entry;
            }
        }
        result.materials.resize(std::max(result.materials.size(), result.mesh->submeshes.size()));
        return result;
    }
};

struct WorldDraw {
    Draw draw;
    const Json* source;
    bool scale;
    std::string id, bodyId;
};

struct JellyDraw {
    Draw draw;
    glm::vec3 start;
    const Json* motion;
    const Json* source;
};

JellyDraw LoadJellyDraw(PlayGraphics& graphics, const Json& source)
{
    const auto agent = source.find("agent");
    const Json* motion = agent != source.end() && !agent->is_null() && agent->contains("motion") ?
        &agent->at("motion") : nullptr;
    return {graphics.LoadDraw(source.at("draw")), UnitySpace::ConvertVector(Vec3(source.at("position"))),
        motion, &source.at("draw")};
}

std::shared_ptr<MeshBuffer> AnimatedMesh(PlayGraphics& graphics, const Json& source, float time, bool loop)
{
    const float seconds = source.at("seconds");
    const auto& frames = source.at("frames");
    if (frames.empty() || seconds <= 0) {
        return nullptr;
    }
    const float elapsed = loop ? std::fmod(time, seconds) : time;
    const auto index = std::min(frames.size() - 1, static_cast<std::size_t>(elapsed * source.at("frequency").get<float>()));
    return graphics.GetMesh(frames.at(index), source.at("clipId"));
}

class PlayerVisual {
public:
    PlayerVisual(const fs::path& root, const Json& player, const Json& visual)
        : motion(ContentSource(root), player, visual), mesh(motion.RestGeometry(), true)
    {
    }

    const MeshBuffer& Update(MoveMode mode, float delta, const glm::mat4& model, glm::vec3 gravity,
        bool scaling, bool paused, const Json* comparison)
    {
        if (comparison != nullptr) {
            mesh.UpdateVertices(motion.SampleReference(*comparison));
        } else if (!paused) {
            mesh.UpdateVertices(motion.Update(mode, delta, model, gravity, scaling, false));
        }
        return mesh;
    }

    void Reset()
    {
        motion.Reset();
        mesh.UpdateVertices(motion.RestGeometry().vertices);
    }

    void DisableCloth() { motion.DisableCloth(); }

private:
    StageFour::PlayerVisualMotion motion;
    MeshBuffer mesh;
};

void RenderDraw(const SampleProgram& program, const Draw& draw, const MeshBuffer& mesh, const glm::mat4& viewProjection,
    const glm::mat4& model, glm::vec3 color = glm::vec3(1))
{
    glFrontFace(UnitySpace::ReversesWinding(model) ? GL_CW : GL_CCW);
    for (std::size_t slot = 0; slot < mesh.submeshes.size(); ++slot) {
        auto material = draw.materials.at(slot);
        material.color *= glm::vec4(color, 1);
        program.Apply(viewProjection * model, material, material.texture ? 1 : 0);
        mesh.Draw(slot);
    }
}

struct Glyph {
    glm::vec2 uvMin, uvMax, bearing, size;
    float advance;
};

void AddQuad(Geometry& geometry, glm::vec2 lower, glm::vec2 upper, glm::vec2 uvMin, glm::vec2 uvMax)
{
    const auto index = static_cast<unsigned int>(geometry.vertices.size());
    geometry.vertices.insert(geometry.vertices.end(), {{{lower, 0}, uvMin},
        {{upper.x, lower.y, 0}, {uvMax.x, uvMin.y}}, {{upper, 0}, uvMax},
        {{lower.x, upper.y, 0}, {uvMin.x, uvMax.y}}});
    geometry.indices.insert(geometry.indices.end(), {index, index + 1, index + 2, index, index + 2, index + 3});
}

class Hud {
public:
    Hud(PlayGraphics& graphics, const Json& source)
    {
        text.texture = LoadTexture(graphics.images, graphics.root / fs::u8path(source.at("atlas").get<std::string>()),
            false, false, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE);
        for (const auto& item : source.at("glyphs")) {
            const std::string name = item.at("text");
            glyphs.emplace(name.at(0), Glyph{Vec2(item.at("uvMin")), Vec2(item.at("uvMax")),
                Vec2(item.at("bearing")), Vec2(item.at("size")), item.at("advance")});
        }
    }

    void DrawHud(const SampleProgram& program, const StageFive::WorldView& world, int width, int height)
    {
        const auto& state = world.player.status;
        const auto paused = world.paused;
        const auto steppingMilk = world.player.steppingMilk;
        const float half = 360.0f * width / height;
        const auto projection = glm::ortho(-half, half, -360.0f, 360.0f);
        Geometry backdrop;
        AddQuad(backdrop, {-half, 300}, {half, 360}, {}, {});
        Geometry words;
        const int remaining = static_cast<int>(std::floor(state.remaining));
        char timer[20]{};
        std::snprintf(timer, sizeof(timer), "%02d:%02d", remaining / 60, remaining % 60);
        AddText(words, timer, {0, 321}, 27, true);
        auto goal = std::string("TARGET ") + std::string(ColorName(state.targetType)) + " LV." + std::to_string(state.targetLevel);
        if (world.mode == "eat_battle") {
            goal = "KILLS " + std::to_string(world.player.kills);
            const auto until = world.player.alive ? world.player.shieldUntilMs : world.player.respawnAtMs;
            if (until > world.elapsedMs) {
                goal += std::string(world.player.alive ? "  SHIELD " : "  RESPAWN ") +
                    std::to_string((until - world.elapsedMs + 999) / 1000);
            }
        } else if (world.mode == "survival") {
            goal = world.player.alive ? "SURVIVAL" : "ELIMINATED";
        } else if (world.mode == "color_paint") {
            goal = "PAINT " + std::to_string(world.player.paintCount);
        } else if (world.player.clearRank) {
            goal = "CLEAR RANK " + std::to_string(world.player.clearRank);
        }
        AddText(words, goal, {-half + 16, 322}, 18);
        const auto score = std::string("LV.") + std::to_string(state.level) + "  SCORE " + std::to_string(state.score);
        AddText(words, score, {half - 105, 322}, 18, true);
        if (steppingMilk) {
            AddText(words, "MILK", {-half + 16, 277}, 17);
        }
        const bool result = world.result.has_value() || (world.player.id.empty() &&
            (state.outcome == Outcome::Success || state.outcome == Outcome::Failure));
        if (result || paused) {
            AddQuad(backdrop, {-246, -116}, {246, 116}, {}, {});
            AddText(words, world.result ? (world.result->winnerId == world.player.id ? "WIN" : "GAME OVER") :
                paused ? "PAUSED" : state.outcome == Outcome::Success ? "CLEAR" : "TIME OUT",
                {0, 46}, 45, true);
            if (result) {
                if (world.result) {
                    for (const auto& entry : world.result->standings) {
                        if (entry.playerId == world.player.id) {
                            AddText(words, "RANK " + std::to_string(entry.rank), {0, -15}, 31, true);
                        }
                    }
                } else {
                    AddText(words, "STARS " + std::to_string(state.stars), {0, -15}, 31, true);
                }
                AddText(words, "ENTER - RESTART", {0, -72}, 18, true);
            } else {
                AddText(words, "P - RESUME", {0, -42}, 21, true);
            }
        }
        Material panel;
        panel.color = {0.03f, 0.035f, 0.06f, 0.78f};
        DrawGeometry(program, projection, panel, backdrop, 0);
        DrawGeometry(program, projection, text, words, 2);
    }

private:
    float Advance(char character) const
    {
        const auto glyph = glyphs.find(character);
        return glyph == glyphs.end() ? glyphs.at('A').advance * 0.5f : glyph->second.advance;
    }

    void AddText(Geometry& geometry, std::string_view words, glm::vec2 position, float height, bool centered = false) const
    {
        const float scale = height / glyphs.at('A').size.y;
        if (centered) {
            for (const auto character : words) {
                position.x -= Advance(character) * scale * 0.5f;
            }
        }
        for (const auto character : words) {
            const auto found = glyphs.find(character);
            if (found != glyphs.end()) {
                const auto& glyph = found->second;
                const glm::vec2 lower = position + glm::vec2(glyph.bearing.x, glyph.bearing.y - glyph.size.y) * scale;
                AddQuad(geometry, lower, lower + glyph.size * scale, glyph.uvMin, glyph.uvMax);
            }
            position.x += Advance(character) * scale;
        }
    }

    static void DrawGeometry(const SampleProgram& program, const glm::mat4& projection,
        const Material& material, Geometry& geometry, int mode)
    {
        geometry.submeshes.push_back({0, static_cast<unsigned int>(geometry.indices.size())});
        const MeshBuffer mesh(geometry);
        program.Apply(projection, material, mode);
        mesh.Draw(0);
    }

    std::map<char, Glyph> glyphs;
    Material text;
};

int RenderPlay(const fs::path& root, const Json& scene, const fs::path& capture, bool checkpoint, EventSink report,
    const std::wstring_view viewName, int stage, const UserFiles& userFiles, const fs::path& snapshots, bool hostReplay)
{
    const bool wholeMap = scene.value("wholeMap", false);
    const bool stageFour = stage >= 4;
    const bool stageFive = stage == 5;
    const Json* comparison = nullptr;
    if (!stageFive && !viewName.empty()) {
        const auto requested = fs::path(viewName).u8string();
        const auto& cases = scene.at("visual").at("cases");
        const auto found = std::find_if(cases.begin(), cases.end(), [&](const Json& sample) {
            return sample.at("name") == requested;
        });
        if (found != cases.end()) {
            comparison = &*found;
        } else if (viewName == L"lens" || viewName == L"perspective" || viewName == L"map-turn") {
            comparison = &cases.front();
        } else {
            throw std::runtime_error("Unknown Stage 4 comparison view.");
        }
    }
    GlfwPlayPlatform platform(stageFive ? "JellyGame OpenGL" : stageFour ? "JellyGame OpenGL - Stage 4" :
        wholeMap ? "JellyGame OpenGL - Full Map" : "JellyGame OpenGL - Stage 2", capture.empty());
    CheckImageResult(CoInitializeEx(nullptr, COINIT_MULTITHREADED), root);
    const ComLifetime com;
    ComPtr<IWICImagingFactory> images;
    CheckImageResult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&images)), root);
    PlayGraphics graphics{images.Get(), root, !stageFour};
    const SampleProgram program;
    Hud hud(graphics, scene.at("font"));
    std::unique_ptr<StageFive::Presentation> presentation;
    if (stageFive) {
        presentation = std::make_unique<StageFive::Presentation>(root, images.Get(), !capture.empty(), report, userFiles);
        if (!viewName.empty()) {
            presentation->SetCaptureView(viewName);
        }
    }
    std::unique_ptr<StageFour::Passes> passes;
    std::unique_ptr<PlayerVisual> playerVisual;
    Draw water;
    if (stageFour) {
        const auto& visual = scene.at("visual");
        passes = std::make_unique<StageFour::Passes>(root, visual, images.Get());
        playerVisual = std::make_unique<PlayerVisual>(root, scene.at("player"), visual);
        if (viewName == L"water") {
            water = graphics.LoadDraw(visual.at("waterProbe"));
        }
    }
    std::vector<WorldDraw> terrain;
    for (const auto& item : scene.at("world")) {
        terrain.push_back({graphics.LoadDraw(item.at("draw")), &item.at("draw"), item.at("scale"),
            item.at("draw").at("id"), item.at("bodyId")});
    }
    std::vector<JellyDraw> jellyDraws, spawnedDraws;
    std::map<std::string, const Json*> pudding;
    for (const auto& item : scene.at("jellies")) {
        jellyDraws.push_back(LoadJellyDraw(graphics, item));
    }
    if (wholeMap) {
        const auto& map = scene.at("map");
        for (const auto& item : map.at("templates")) {
            spawnedDraws.push_back(LoadJellyDraw(graphics, item));
        }
        for (const auto& item : map.at("pudding")) {
            pudding.emplace(item.at("rendererId"), &item.at("motion"));
        }
    }
    const auto player = graphics.LoadDraw(scene.at("player"));
    const auto spawn = UnitySpace::ConvertVector(Vec3(scene.at("spawn")));
    const float spawnScale = scene.at("playerScale");
    const auto spawnRotation = UnitySpace::ConvertRotation(Rotation(scene.at("playerRotation")));
    const auto childModel = glm::inverse(UnitySpace::MakeTransform(spawn, spawnRotation, glm::vec3(spawnScale))) * player.model;
    const auto& fail = scene.at("failure");
    const auto gravity = UnitySpace::ConvertVector(Vec3(scene.at("gravity")));

    const auto seed = capture.empty() ? static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count()) : 47u;
    StageFive::ClientSessionController sessions(scene);
    bool onlineActive = false, background = false;
#ifdef JELLYGAME_MULTIPLAYER
    std::optional<StageFive::OnlineGame> online;
    if (presentation && capture.empty() && snapshots.empty() && !hostReplay) {
        StageFive::StartServer startServer;
#ifdef JELLYGAME_HOSTING
        startServer = StageFive::HostInApp(StageAsset::ContentSource(root));
#endif
        online.emplace(sessions, StageAsset::ContentSource(root), std::move(startServer));
        presentation->SyncOnline(online->panel, scene.at("font"));
    }
#endif
    const auto onEvent = [&](std::string_view event, std::size_t value) {
        if (report) {
            report(event, value);
        }
        if (presentation) {
            presentation->HandleEvent(event, value);
        }
    };
    std::optional<StageFive::SnapshotPlayback> playback;
    StageFive::WorldView replayView;
    std::optional<StageFive::TileVisual> tileVisual;
    std::optional<JellyCore::HostReplay> host;
    if (hostReplay) {
        host.emplace(StageAsset::ContentSource(root), StageAsset::ReadJson(snapshots));
    } else if (!snapshots.empty()) {
        playback.emplace(StageAsset::ReadJson(snapshots), scene);
    } else {
        auto& offline = sessions.StartOffline(StageAsset::ContentSource(root), seed, onEvent);
        auto& game = offline.game;
        auto& session = offline.client;
        if (checkpoint) {
            game.PlaceAtScale();
        }
        if (!capture.empty() && comparison == nullptr && (!presentation || presentation->HasWorld())) {
            constexpr float sampleSeconds = 1.0f / 60;
            for (int frame = 0; frame < 120; ++frame) {
                session.AdvanceWorld(sampleSeconds, {});
                if (passes) {
                    const auto& motor = game.GetPlayer();
                    const auto pose = UnitySpace::MakeTransform(motor.GetPosition(), motor.GetRotation(),
                        glm::vec3(game.GetSession().GetState().modelScale)) * childModel;
                    passes->AdvanceMinimap(motor.GetPosition(), sampleSeconds);
                    playerVisual->Update(motor.GetMode(), sampleSeconds, pose, gravity,
                        game.GetSession().IsScaleBlending(), false, nullptr);
                }
            }
        }
    }
    platform.ResetFrameTime();
    float sceneTime = capture.empty() ? 0.0f : 2.0f;
    const bool defaultProjection = !stageFour || scene.at("visual").value("orthographic", true);
    bool orthographic = defaultProjection && viewName != L"perspective", previewLens = viewName == L"lens";
    while (!platform.ShouldClose()) {
        platform.PollEvents();
        if (onlineActive && background != !platform.IsFocused()) {
            background = !platform.IsFocused();
            presentation->SetSuspended(background);
            platform.DiscardInput();
        }
        if (!onlineActive && presentation && capture.empty() && !platform.IsFocused()) {
            // The shipped Unity player suspends frame updates and audio in the background.
            presentation->SetSuspended(true);
            while (!platform.ShouldClose() && !platform.IsFocused()) {
                platform.WaitEvents();
            }
            if (!platform.ShouldClose()) {
                platform.DiscardInput();
                presentation->SetSuspended(false);
            }
            platform.ResetFrameTime();
            continue;
        }
        const auto frameInput = background ? PlayFrameInput{} : platform.ReadInput();
        if (!presentation && frameInput.backHeld) {
            break;
        }
        const auto seconds = platform.FrameSeconds();
        if (host) {
            if (frameInput.restartPressed || (frameInput.enterPressed && host->Result())) {
                host.emplace(StageAsset::ContentSource(root), StageAsset::ReadJson(snapshots));
                passes->ResetCamera();
                playerVisual->Reset();
                sceneTime = 0;
            }
            const bool playing = !host->Result();
            host->Advance(capture.empty() ? seconds : 0.0, frameInput.game);
            for (const auto& event : host->ConsumeEvents()) {
                if (report) {
                    report(event.kind, event.value);
                }
            }
            if (playing && host->Result()) {
                std::cout << JellyCore::Encode(*host->Result()).dump() << std::endl;
            }
            replayView.ReadSnapshot(host->Snapshot(), "keyboard", scene);
        } else if (playback) {
            if (frameInput.restartPressed || (frameInput.enterPressed && playback->View().result)) {
                playback->Restart();
                passes->ResetCamera();
                playerVisual->Reset();
                sceneTime = 0;
            } else if (capture.empty()) {
                playback->Advance(seconds);
            }
        }
        auto command = StageFive::Command::None;
        if (!host && !playback && presentation && capture.empty()) {
            const auto* offline = sessions.GetOffline();
            const bool failing = offline && offline->game.GetSession().GetState().outcome == Outcome::Failing;
            command = presentation->Update(frameInput.screen, seconds, failing);
#ifdef JELLYGAME_MULTIPLAYER
            if (online) {
                const bool wasPlaying = online->panel.playing;
                if (background) {
                    online->UpdateUnfocused(std::chrono::steady_clock::now(), true);
                } else {
                    online->Update(std::chrono::steady_clock::now(), frameInput.game, true, onEvent);
                }
                presentation->SyncOnline(online->panel, scene.at("font"));
                onlineActive = online->panel.active;
                if (!wasPlaying && online->panel.playing) {
                    passes->ResetCamera();
                    playerVisual->Reset();
                    sceneTime = 0;
                }
                if (onlineActive) {
                    const auto& local = sessions.GetWorldView().player;
                    presentation->SetFootsteps(online->panel.playing && local.motion == MoveMode::Move, local.steppingMilk);
                } else if (!sessions.GetOffline()) {
                    sessions.StartOffline(StageAsset::ContentSource(root), seed, onEvent);
                }
            }
#endif
        }
        if (!host && !playback && !onlineActive) {
            auto& offline = *sessions.GetOffline();
            auto& game = offline.game;
            auto& session = offline.client;
            const auto state = game.GetSession().GetState().outcome;
            if (command == StageFive::Command::Exit) {
                break;
            }
            if (command == StageFive::Command::Restart ||
                (!presentation && (frameInput.restartPressed || (frameInput.enterPressed &&
                    (state == Outcome::Success || state == Outcome::Failure))))) {
                session.Restart();
                if (passes) {
                    passes->ResetCamera();
                    playerVisual->Reset();
                    sceneTime = 0;
                    orthographic = defaultProjection;
                    previewLens = false;
                }
                if (checkpoint) {
                    game.PlaceAtScale();
                }
            }
            if (!presentation && passes && frameInput.projectionPressed) {
                orthographic = !orthographic;
            }
            if (!presentation && passes && frameInput.lensPressed) {
                previewLens = !previewLens;
            }
            if (presentation) {
                session.Advance(presentation->GetScreen(), presentation->AcceptsGameInput(),
                    capture.empty() && presentation->HasWorld(), command == StageFive::Command::Restart ? 0 : seconds,
                    frameInput.game);
                const auto result = session.ReadFrame(presentation->GetScreen());
                if (result.resultStars) {
                    presentation->ShowResult(*result.resultStars);
                }
                presentation->SetFootsteps(result.footsteps, result.steppingMilk);
            } else if (capture.empty()) {
                session.AdvanceWorld(seconds, frameInput.game);
            }
            sessions.RefreshOfflineView();
        }
        const auto& world = playback ? playback->View() : host ? replayView : sessions.GetWorldView();
        const auto& status = world.player.status;
        const float delta = world.paused || world.player.status.outcome != Outcome::Playing ? 0.0f :
            capture.empty() ? static_cast<float>(std::clamp(seconds, 0.0, 1.0 / 15)) : 1.0f / 60;
        sceneTime += delta;
        const auto framebufferSize = platform.FramebufferSize();
        const auto width = framebufferSize.x;
        const auto height = framebufferSize.y;
        if (width <= 0 || height <= 0 || background) {
            if (onlineActive) {
                platform.WaitNetworkFrame();
            } else {
                platform.WaitEvents();
            }
            continue;
        }
        if (presentation && !presentation->HasWorld()) {
            presentation->Draw(program, status, width, height, glm::mat4(1), glm::vec3(0), false);
            if (!capture.empty()) {
                CaptureImage(images.Get(), capture, width, height);
                return 0;
            }
            platform.Present();
            continue;
        }
        const float aspect = static_cast<float>(width) / height;
        const float size = comparison != nullptr ? comparison->at("size").get<float>() : status.cameraSize;
        const auto playerPosition = comparison != nullptr ? UnitySpace::ConvertVector(Vec3(comparison->at("position"))) :
            world.player.position;
        const auto cameraPosition = comparison != nullptr ? playerPosition + UnitySpace::ConvertVector(Vec3(scene.at("cameraOffset"))) :
            world.camera;
        auto playerRotation = comparison != nullptr ? spawnRotation : world.player.rotation;
        if (viewName == L"map-turn") {
            playerRotation = glm::angleAxis(-glm::half_pi<float>(), glm::vec3(0, 1, 0)) * playerRotation;
        }
        const auto view = glm::inverse(UnitySpace::MakeTransform(cameraPosition,
            UnitySpace::ConvertRotation(world.cameraRotation), glm::vec3(1)));
        const float nearPlane = scene.at("cameraNear"), farPlane = scene.at("cameraFar");
        const auto projection = orthographic ? glm::ortho(-size * aspect, size * aspect, -size, size, nearPlane, farPlane) :
            glm::perspective(glm::radians(scene.at("visual").at("perspectiveFov").get<float>()), aspect, nearPlane, farPlane);
        const auto viewProjection = projection * view;
        std::vector<StageFour::Item> items;
        if (passes) {
            items.reserve(terrain.size() + jellyDraws.size() + 2);
        } else {
            glViewport(0, 0, width, height);
            glEnable(GL_FRAMEBUFFER_SRGB);
            glEnable(GL_DEPTH_TEST);
            glEnable(GL_CULL_FACE);
            glDisable(GL_BLEND);
            glClearColor(0.11f, 0.055f, 0.055f, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        }
        const auto submit = [&](const Draw& draw, const Json& source, const MeshBuffer& mesh,
            const glm::mat4& model, bool isPlayer = false, glm::vec3 legacyColor = glm::vec3(1)) {
            if (passes) {
                items.push_back({&source, &mesh, model, isPlayer, legacyColor});
            } else {
                RenderDraw(program, draw, mesh, viewProjection, model, legacyColor);
            }
        };
        if (!world.tiles.empty()) {
            if (!tileVisual) {
                tileVisual.emplace(StageAsset::ContentSource(root), scene);
            }
            const auto& item = terrain.at(tileVisual->index);
            for (const auto& tile : world.tiles) {
                if (tile.phase != "gone" && (tile.phase != "blinking" || world.elapsedMs % 300 < 220)) {
                    submit(item.draw, *item.source, *item.draw.mesh, tileVisual->Model(tile));
                }
            }
        }
        for (const auto& item : terrain) {
            if (!world.tiles.empty()) {
                break;
            }
            if (comparison == nullptr && world.RendererHidden(item.id)) {
                continue;
            }
            auto model = item.draw.model;
            auto mesh = item.draw.mesh;
            if (comparison == nullptr) {
                if (!item.bodyId.empty()) {
                    model = world.BodyTransform(item.bodyId) * model;
                }
                if (item.scale) {
                    model[3].y -= status.scaleDepth;
                }
                if (const auto elapsed = world.PuddingTime(item.id)) {
                    if (auto animated = AnimatedMesh(graphics, *pudding.at(item.id), *elapsed, false)) {
                        mesh = animated;
                    }
                }
                model = world.RotorTransform(item.id) * model;
            }
            submit(item.draw, *item.source, *mesh, model);
        }
        if (comparison != nullptr) {
            for (const auto& jelly : jellyDraws) {
                submit(jelly.draw, *jelly.source, *jelly.draw.mesh, jelly.draw.model);
            }
        } else {
            const auto& jellies = world.Jellies();
            for (std::size_t index = 0; index < jellies.size(); ++index) {
                const auto& jelly = jellies[index];
                if (!jelly.IsConsumed()) {
                    const auto& visual = jelly.visualTemplate >= 0 ? spawnedDraws.at(jelly.visualTemplate) : jellyDraws.at(index);
                    const auto rotation = wholeMap ? jelly.rotation : glm::quat(1, 0, 0, 0);
                    const auto model = UnitySpace::MakeTransform(jelly.position, rotation, glm::vec3(1)) *
                        glm::translate(glm::mat4(1), -visual.start) * visual.draw.model;
                    auto mesh = visual.draw.mesh;
                    if (jelly.walking && visual.motion != nullptr && !visual.motion->is_null()) {
                        if (auto animated = AnimatedMesh(graphics, *visual.motion, jelly.walkTime, true)) {
                            mesh = animated;
                        }
                    }
                    const auto color = static_cast<std::size_t>(jelly.type);
                    const auto tint = color < 6 ? glm::vec3(world.goalColors.at(color)) / 255.0f : glm::vec3(1);
                    const auto painted = world.tints.find(jelly.id);
                    submit(visual.draw, *visual.source, *mesh, model, painted != world.tints.end(),
                        painted != world.tints.end() ? painted->second : glm::mix(glm::vec3(1), tint, 0.72f));
                }
            }
        }
        const float modelScale = comparison != nullptr ? comparison->at("meshScale").get<float>() : status.modelScale;
        const auto model = UnitySpace::MakeTransform(playerPosition, playerRotation, glm::vec3(modelScale)) * childModel;
        const MeshBuffer* playerMesh = player.mesh.get();
        if (comparison == nullptr && (status.outcome == Outcome::Failing || status.outcome == Outcome::Failure)) {
            const auto& frames = fail.at("frames");
            const auto index = std::min(frames.size() - 1,
                static_cast<std::size_t>(status.failAnimationTime * fail.at("samplesPerSecond").get<double>()));
            playerMesh = graphics.GetMesh(frames.at(index), fail.at("clipId")).get();
            if (playerVisual) {
                playerVisual->DisableCloth();
            }
        } else if (playerVisual) {
            playerMesh = &playerVisual->Update(world.player.motion, delta, model, gravity,
                world.player.scaleBlending, world.paused, comparison);
        }
        const auto playerColor = glm::vec3(status.renderedColor) / 255.0f;
        if (world.player.alive) {
            submit(player, scene.at("player"), *playerMesh, model, true, playerColor);
        }
        for (const auto& other : world.others) {
            if (!other.alive) {
                continue;
            }
            const auto pose = UnitySpace::MakeTransform(other.position, other.rotation,
                glm::vec3(other.status.modelScale)) * childModel;
            submit(player, scene.at("player"), *player.mesh, pose, true, glm::vec3(other.status.renderedColor) / 255.0f);
        }
        if (water.mesh) {
            submit(water, scene.at("visual").at("waterProbe"), *water.mesh, water.model);
        }
        if (passes) {
            const float time = comparison != nullptr ? comparison->value("shaderTime", 0.0f) : sceneTime;
            passes->Render(items, {view, projection, cameraPosition, playerPosition, playerRotation, playerColor, time, delta,
                orthographic, comparison != nullptr, comparison != nullptr && viewName != L"start", previewLens,
                presentation && !presentation->ShowsMinimap()}, width, height);
        }

        if (presentation) {
            const bool goalReached = world.player.goalReached;
            presentation->Draw(program, status, width, height, viewProjection, playerPosition, goalReached);
        } else if (comparison == nullptr) {
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            hud.DrawHud(program, world, width, height);
        }
        if (const auto error = glGetError(); error != GL_NO_ERROR) {
            throw std::runtime_error("Play scene OpenGL error " + std::to_string(error));
        }
        if (!capture.empty()) {
            CaptureImage(images.Get(), capture, width, height);
            if (passes && !presentation) {
                auto mapCapture = capture;
                mapCapture.replace_extension(std::wstring(L".minimap") + capture.extension().wstring());
                passes->CaptureMinimap(mapCapture);
            }
            return 0;
        }
        platform.Present();
    }
    return 0;
}

void VerifyWalkingCloth(const Geometry& rest, const std::vector<Geometry>& frames, const Json& scene, const EventSink& report)
{
    const auto& visual = scene.at("visual");
    const auto& settings = visual.at("cloth");
    StageFour::Cloth cloth(rest, settings.at("distances").get<std::vector<float>>(), settings.at("damping"),
        settings.at("stretching"), settings.at("bending"), settings.at("rebuildFrames"));
    const auto model = glm::mat3(ModelMatrix(scene.at("player").at("localToWorld")));
    const auto gravity = glm::inverse(model) * UnitySpace::ConvertVector(Vec3(scene.at("gravity")));
    const float duration = visual.at("walk").at("seconds"), frequency = visual.at("walk").at("frequency");
    const float clearance = scene.at("playerCollider").at("skin").get<float>() * scene.at("playerScale").get<float>();
    constexpr float frameSeconds = 1.0f / 60;
    constexpr std::size_t framesToCheck = 20 * 60;
    float extraDrop = 0;
    for (std::size_t tick = 0; tick < framesToCheck; ++tick) {
        const float sample = std::fmod(tick * frameSeconds, duration) * frequency;
        const auto first = std::min(static_cast<std::size_t>(sample), frames.size() - 1);
        const auto& firstPose = frames[first].vertices;
        const auto& secondPose = frames[std::min(first + 1, frames.size() - 1)].vertices;
        auto pose = firstPose;
        for (std::size_t vertex = 0; vertex < pose.size(); ++vertex) {
            pose[vertex].position = glm::mix(firstPose[vertex].position, secondPose[vertex].position, sample - first);
        }
        const auto deformed = cloth.Update(pose, frameSeconds, gravity, false, false);
        float posedFloor = (model * pose.front().position).y;
        float deformedFloor = (model * deformed.front().position).y;
        for (std::size_t vertex = 1; vertex < pose.size(); ++vertex) {
            posedFloor = std::min(posedFloor, (model * pose[vertex].position).y);
            deformedFloor = std::min(deformedFloor, (model * deformed[vertex].position).y);
        }
        extraDrop = std::max(extraDrop, posedFloor - deformedFloor);
    }
    if (extraDrop > clearance) {
        throw std::runtime_error("Stage 4 walk Cloth dropped below its skinned pose by " + std::to_string(extraDrop));
    }
    if (report) {
        report("StageFourWalkClothFramesVerified", framesToCheck);
    }
    std::cout << "Verified 20 seconds of looped walk Cloth. Max downward offset below the pose: " << extraDrop << " m.\n";
}

void VerifyVisualData(const fs::path& root, const Json& scene, const EventSink& report)
{
    const auto require = [](bool condition, const char* error) {
        if (!condition) {
            throw std::runtime_error(error);
        }
    };
    const auto& visual = scene.at("visual");
    const auto& map = visual.at("minimap");
    require(map.at("width") == 256 && map.at("height") == 256 &&
        map.at("mask") != visual.at("cameraMask") && !map.at("arrowIds").empty(), "Invalid Stage 4 minimap data.");
    const auto& environment = visual.at("sky");
    const auto dimension = environment.at("size").get<std::uintmax_t>();
    require(fs::file_size(root / fs::u8path(environment.at("file").get<std::string>())) ==
        6 * dimension * dimension * sizeof(float) * 4, "Invalid Stage 4 cubemap size.");
    const auto& player = scene.at("player");
    const auto initial = LoadGeometry(root / fs::u8path(player.at("meshFile").get<std::string>()), "Stage 4 player");
    const auto& cloth = visual.at("cloth");
    require(initial.vertices.size() == cloth.at("distances").size() &&
        cloth.at("maximumVertexDifference").get<float>() < 0.0001f,
        "Stage 4 cloth pin mapping no longer matches the sampled player.");
    std::size_t poses = 0;
    std::vector<Geometry> walkFrames;
    for (const std::string_view name : {"idle", "walk", "jump"}) {
        const auto& motion = visual.at(std::string(name));
        require(motion.at("seconds").get<float>() > 0 && motion.at("frequency").get<float>() > 0 &&
            !motion.at("frames").empty(), "Stage 4 animation has an empty or invalid timeline.");
        for (const std::string path : motion.at("frames")) {
            auto frame = LoadGeometry(root / fs::u8path(path), std::string(name));
            require(frame.vertices.size() == initial.vertices.size() && frame.indices == initial.indices,
                "Stage 4 animated mesh topology differs from its rest pose.");
            if (name == "walk") {
                walkFrames.push_back(std::move(frame));
            }
            ++poses;
        }
    }
    if (report) {
        report("StageFourVisualPosesVerified", poses);
    }
    std::cout << "Verified " << poses << " Stage 4 poses, cubemap byte layout, cloth vertex count and minimap settings.\n";
    VerifyWalkingCloth(initial, walkFrames, scene, report);
}
}

int RunPlayScene(const fs::path& root, const fs::path& trace, const fs::path& capture,
    bool scaleCheckpoint, bool verify, int stage, const std::wstring_view view, const fs::path& snapshots, bool hostReplay)
{
    try {
        const auto scene = ContentSource(root).ReadJson("play.json");
        const bool wholeMap = stage >= 3;
        const auto visual = scene.find("visual");
        // JsonUtility serializes the null visual record in Stage 2 and 3 as an object with default fields.
        const bool visuals = visual != scene.end() && visual->is_object() &&
            !visual->value("unityVersion", std::string{}).empty();
        if (scene.value("wholeMap", false) != wholeMap || visuals != (stage >= 4)) {
            throw std::runtime_error("The play.json export does not match the requested stage.");
        }
        const UserFiles userFiles(stage == 5 && !verify && capture.empty() ? WindowsUserDirectory() : fs::path{});
        const auto logPath = trace.empty() ? userFiles.RuntimeLog() : trace;
        std::ofstream log;
        if (!trace.empty()) {
            log.exceptions(std::ios::badbit | std::ios::failbit);
        }
        const auto checkLog = [&] {
            if (log.fail()) {
                std::cerr << "Unable to write the runtime log: " << logPath << '\n';
                log.close();
            }
        };
        if (!logPath.empty()) {
            log.open(logPath);
            log << "sequence,event,value\n";
            log.flush();
            checkLog();
        }
        std::size_t sequence = 0;
        const auto report = [&](std::string_view event, std::size_t value) {
            if (log.is_open()) {
                log << ++sequence << ',' << event << ',' << value << '\n';
                log.flush();
                checkLog();
            }
        };
        if (verify) {
            if (wholeMap) {
                StageThree::VerifyMap(root, scene, report);
                if (visuals) {
                    VerifyVisualData(root, scene, report);
                    VerifyGrownScale(root, scene, report);
                }
                if (stage == 5) {
                    StageFive::Presentation::Verify(root, scene, report);
                }
            } else {
                VerifyPlay(root, scene, report);
            }
            return 0;
        }
        return RenderPlay(root, scene, capture, scaleCheckpoint, report, view, stage, userFiles, snapshots, hostReplay);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
