#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/services/ui_resources.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <map>
#include <optional>

namespace cabbird::plugins::world_hud {

inline std::string IconPath(native::Runtime& runtime, native::Object* row, std::string_view getter,
                            std::string_view prefix) noexcept {
    try {
        if (!row || !runtime.Api().v1.il2cpp_array_length) return {};
        const auto* method = runtime.TryMethod(runtime.Api().v1.il2cpp_object_get_class(row), getter, "System.String[]");
        auto* paths = method ? runtime.Invoke(method, row) : nullptr;
        if (!paths || runtime.Api().v1.il2cpp_array_length(paths) == 0) return {};
        auto path = runtime.View().ReadString(runtime.ArrayGet(paths, 0), 256).value_or(std::string{});
        return path.starts_with(prefix) ? std::move(path) : std::string{};
    } catch (...) { return {}; }
}

struct HudIcon {
    CabbirdGenerationHandleV1 handle{};
    float aspect{1};
};

class HudIcons {
    using Runtime = native::Runtime;
    using Object = native::Object;
    using Time = std::chrono::steady_clock::time_point;
    static constexpr auto kGameObject = "UnityEngine.GameObject";
    static constexpr auto kImage = "Lens.Framework.UI.LImage";
    static constexpr auto kLoadType = "Azur.Gameplay.UI.ELImageLoadType";
    static constexpr auto kRender = "UnityEngine.RenderTexture";
    static constexpr auto kTexture = "UnityEngine.Texture";
    static constexpr int kIconSize = 48;
    int outputWidth_{kIconSize}, outputHeight_{kIconSize}, sourceLimit_{512};
    static constexpr auto kRequest = "UnityEngine.Rendering.AsyncGPUReadbackRequest";
    static constexpr auto kFormat = "UnityEngine.TextureFormat";
    static constexpr auto kInt = "System.Int32";
    static constexpr auto kCallback = "System.Action<UnityEngine.Rendering.AsyncGPUReadbackRequest>";

    struct Entry {
        HudIcon icon;
        Time last_used{}, retry_after{};
        std::size_t failures{};
    };
    struct Pending {
        std::string path;
        Time deadline;
        std::optional<native::Root> object, image, readback;
        float aspect{1};
        int retries{};
        int width{},height{};
    };

public:
    HudIcons() = default;
    // Report canvases are larger than a 48 px world marker. Keep the default
    // HUD surface untouched. Only report consumers use these larger sizes.
    enum class Surface { Panorama, Card, Emblem };
    explicit HudIcons(Surface surface)
        : outputWidth_(surface==Surface::Panorama ? 1280 : surface==Surface::Card ? 768 : 256),
          outputHeight_(surface==Surface::Panorama ? 720 : outputWidth_), sourceLimit_(4096) {}

    void OnSceneChange() {
        next_.clear();
        failures_ = 0;
        lastFailure_ = "none";
        std::erase_if(entries_, [](const auto& item) { return !item.second.icon.handle.id; });
    }

    bool HasWork() const { return pending_.has_value() || !next_.empty(); }
    void CancelQueued() { next_.clear(); }
    std::string Statistics() const {
        return " icon_cache=" + std::to_string(entries_.size()) + " icon_pending=" + std::to_string(HasWork()) +
            " icon_failures=" + std::to_string(failures_) + " last_failure=" + lastFailure_;
    }

    HudIcon Find(std::string_view path, Time now) {
        if (path.empty()) return {};
        if (const auto it = entries_.find(path); it != entries_.end()) {
            it->second.last_used = now;
            if (it->second.icon.handle.id || now < it->second.retry_after) return it->second.icon;
        }
        if (next_.empty() && (!pending_ || pending_->path != path)) next_ = path;
        return {};
    }

    void Tick(Runtime& r, const CabbirdTextureServiceV1& textures, Time now) {
        if (!pending_) {
            if (next_.empty()) return;
            pending_.emplace(Pending{std::exchange(next_, {}), now + std::chrono::seconds(3)});
        }
        HudIcon icon;
        try {
            if (now >= pending_->deadline)
                Failed(pending_->readback ? "gpu_timeout" : "sprite_timeout");
            else if (!Advance(r, [&](const CabbirdTextureRequestV1& upload, float aspect) {
                if (!sdk::Succeeded(textures.request(textures.user, &upload, &icon.handle))) return Failed("texture_upload");
                icon.aspect = aspect;
                return true;
            })) return;
        } catch (const std::exception&) {
            Failed("exception");
            Finish(r, textures, {}, now);
            throw;
        }
        Finish(r, textures, icon, now);
    }

    // A report may go minutes (and a scene unload) between two reads.
    // Keep this target only until its asynchronous copy has completed. A
    // managed reference alone does not retain the Unity render resource.
    const char* LastFailure() const { return lastFailure_; }
    template<class Receive>
    bool ReadOnce(Runtime& r, std::string_view path, Time now, Receive receive) {
        if (pending_ && pending_->path != path) Stop(r);
        if (!pending_) {
            lastFailure_="none";
            pending_.emplace(Pending{std::string(path),now + std::chrono::milliseconds(1200)});
        }
        try {
            if (now>=pending_->deadline) Failed(pending_->readback ? "gpu_timeout" : "sprite_timeout");
            else if (!Advance(r,receive)) return false;
        } catch (...) {
            Stop(r);
            throw;
        }
        Stop(r);
        return true;
    }

    [[nodiscard]] bool ReadingPixels() const { return pending_ && pending_->readback; }
    [[nodiscard]] bool NeedsCleanup() const { return surface_ || (pending_ && pending_->object); }
    void Stop(Runtime& r) {
        std::exception_ptr failure;
        try { ReleaseAsset(r); } catch (...) { failure = std::current_exception(); }
        auto surface = std::exchange(surface_, std::nullopt);
        if (surface) {
            try { Destroy(r, surface->Get()); }
            catch (...) { if (!failure) failure = std::current_exception(); }
        }
        surfaceWidth_ = surfaceHeight_ = 0;
        if (failure) std::rethrow_exception(failure);
    }

private:
    bool Failed(const char* reason) {
        ++failures_;
        lastFailure_ = reason;
        return true; // This request is complete. Do not retry it every frame.
    }

    void Load(Runtime& r) {
        auto* object = r.New(kGameObject, false);
        r.Invoke(r.Method(kGameObject, ".ctor", "System.Void", {"System.String"}), object, {r.String("Cabbird HUD icon")});
        pending_->object.emplace(r, object);
        auto* image = r.Invoke(r.Method(kGameObject, "AddComponent", "UnityEngine.Component", {"System.Type"}),
            object, {r.SystemType(kImage)});
        native::Require(image, "World HUD image loader is unavailable");
        pending_->image.emplace(r, image);
        auto loadType = r.Enum(kLoadType, "ForceAsync");
        bool atlas = outputWidth_==kIconSize || !pending_->path.starts_with("UI/Texture/");
        r.Invoke(r.Method(kImage, "LoadSprite", "System.Void", {"System.String", "System.Boolean", kLoadType, "System.Action"}),
            image, {r.String(pending_->path), &atlas, &loadType, nullptr});
    }

    Object* BeginReadback(Runtime& r, Object* sprite) {
        auto rotation = r.Value<std::int32_t>(r.Invoke(r.Method("UnityEngine.Sprite", "get_packingRotation",
            "UnityEngine.SpritePackingRotation"), sprite), "UnityEngine.SpritePackingRotation");
        if (rotation != r.Enum("UnityEngine.SpritePackingRotation", "None")) return nullptr;
        struct Region { float x, y, width, height; };
        const auto rect = r.Value<Region>(r.Invoke(r.Method("UnityEngine.Sprite", "get_textureRect", "UnityEngine.Rect"), sprite),
            "UnityEngine.Rect");
        auto* texture = r.Invoke(r.Method("UnityEngine.Sprite", "get_texture", "UnityEngine.Texture2D"), sprite);
        if (!texture || !(rect.x >= 0 && rect.x <= 16384 && rect.y >= 0 && rect.y <= 16384 &&
            rect.width >= 1 && rect.width <= sourceLimit_ && rect.height >= 1 && rect.height <= sourceLimit_)) return nullptr;
        const auto width = r.Value<int>(r.Invoke(r.Method(kTexture, "get_width", kInt), texture));
        const auto height = r.Value<int>(r.Invoke(r.Method(kTexture, "get_height", kInt), texture));
        if (rect.x + rect.width > width || rect.y + rect.height > height) return nullptr;

        // Fixed square for the HUD. Reports keep the sprite's original pixels
        // up to their display budget; do not rescale a small source twice.
        pending_->width=outputWidth_;
        pending_->height=outputHeight_;
        if (outputWidth_!=kIconSize) {
            const float scale=std::min({1.f,outputWidth_/rect.width,outputHeight_/rect.height});
            pending_->width=std::max(1,int(rect.width*scale+.5f));
            pending_->height=std::max(1,int(rect.height*scale+.5f));
        }
        if (surface_ && (surfaceWidth_ != pending_->width || surfaceHeight_ != pending_->height)) {
            auto old = std::exchange(surface_, std::nullopt);
            surfaceWidth_ = surfaceHeight_ = 0;
            Destroy(r, old->Get());
        }
        if (!surface_) {
            auto* target = r.New(kRender, false);
            int w=pending_->width, h=pending_->height, depth=0;
            auto format = r.Enum("UnityEngine.RenderTextureFormat", "ARGB32");
            r.Invoke(r.Method(kRender, ".ctor", "System.Void",
                {kInt, kInt, kInt, "UnityEngine.RenderTextureFormat"}), target, {&w, &h, &depth, &format});
            surface_.emplace(r, target);
            surfaceWidth_ = w;
            surfaceHeight_ = h;
        }
        auto* target = surface_->Get();
        pending_->aspect = rect.width / rect.height;
        // Unity sprite rectangles are bottom-origin. The HUD consumes top-down RGBA.
        struct UV { float x, y; };
        UV scale{rect.width / width, -rect.height / height};
        UV offset{rect.x / width, (rect.y + rect.height) / height};
        const auto* blit = r.Method("UnityEngine.Graphics", "Blit", "System.Void",
            {kTexture, kRender, "UnityEngine.Vector2", "UnityEngine.Vector2"}, true);
        const auto* restore = r.Method(kRender, "set_active", "System.Void", {kRender}, true);
        auto* previous = r.Invoke(r.Method(kRender, "get_active", kRender, {}, true), nullptr);
        try { r.Invoke(blit, nullptr, {texture, target, &scale, &offset}); }
        catch (...) { r.Invoke(restore, nullptr, {previous}); throw; }
        r.Invoke(restore, nullptr, {previous});
        return RequestPixels(r, target);
    }

public:
    static Object* RequestPixels(Runtime& r, Object* target) {
        std::int32_t mip{};
        auto format = r.Enum(kFormat, "RGBA32");
        return r.Invoke(r.Method("UnityEngine.Rendering.AsyncGPUReadback", "Request", kRequest,
            {kTexture, kInt, kFormat, kCallback}, true), nullptr, {target, &mip, &format, nullptr});
    }

    // Game-domain only. The caller owns the RenderTexture and verifies
    // completion before visiting. The span is valid only during receive.
    template<class Receive,class Fail>
    static bool VisitPixels(Runtime& r,Object* request,int expectedWidth,int expectedHeight,
                            float aspect,Receive receive,Fail fail) {
        const auto width = r.Value<std::int32_t>(r.Invoke(r.Method(kRequest, "get_width", kInt), request));
        const auto height = r.Value<std::int32_t>(r.Invoke(r.Method(kRequest, "get_height", kInt), request));
        const auto size = r.Value<std::int32_t>(r.Invoke(r.Method(kRequest, "get_layerDataSize", kInt), request));
        if (width <= 0 || height <= 0 || width != expectedWidth || height != expectedHeight ||
            static_cast<std::int64_t>(size) != static_cast<std::int64_t>(width) * height * 4)
            return fail("pixel_format");
        std::int32_t layer{};
        const auto pointer = r.Value<std::uintptr_t>(r.Invoke(r.Method(kRequest, "GetDataRaw", "System.IntPtr", {kInt}),
            request, {&layer}), "System.IntPtr");
        if (!pointer) return fail("empty_pixels");
        CabbirdTextureRequestV1 upload{sizeof(upload)};
        upload.format = CABBIRD_TEXTURE_FORMAT_V1_RGBA8;
        upload.width = static_cast<std::uint32_t>(width);
        upload.height = static_cast<std::uint32_t>(height);
        upload.encoded_bytes = {reinterpret_cast<const std::uint8_t*>(pointer), static_cast<std::size_t>(size)};
        return receive(upload, aspect);
    }

private:
    static void Destroy(Runtime& r, Object* object) {
        r.Invoke(r.Method("UnityEngine.Object", "Destroy", "System.Void", {"UnityEngine.Object"}, true),
            nullptr, {object});
    }

    template<class Receive>
    bool Advance(Runtime& r, Receive receive) {
        if (!pending_->image) {
            Load(r);
            return false;
        }
        if (!pending_->readback) {
            auto* sprite = r.Invoke(r.Method("UnityEngine.UI.Image", "get_sprite", "UnityEngine.Sprite"), pending_->image->Get());
            if (!sprite) return false;
            auto* request = BeginReadback(r, sprite);
            if (!request) return Failed("sprite_region");
            pending_->readback.emplace(r, request);
            return false;
        }
        auto* request = pending_->readback->Get();
        if (!r.Value<bool>(r.Invoke(r.Method(kRequest, "get_done", "System.Boolean"), request))) return false;
        if (r.Value<bool>(r.Invoke(r.Method(kRequest, "get_hasError", "System.Boolean"), request))) {
            // Unity also reports hasError when Game missed the one-frame result.
            // Retry the existing surface only, within the original deadline.
            if (pending_->retries >= 2) return Failed("gpu_readback");
            auto* retry = RequestPixels(r, surface_->Get());
            if (!retry) return Failed("gpu_readback");
            ++pending_->retries;
            pending_->readback->Reset(retry);
            return false;
        }
        return VisitPixels(r,request,pending_->width,pending_->height,pending_->aspect,receive,
            [&](const char* why) { return Failed(why); });
    }

    void ReleaseAsset(Runtime& r) {
        auto pending = std::exchange(pending_, std::nullopt);
        if (pending && pending->object) Destroy(r, pending->object->Get());
    }

    void Finish(Runtime& r, const CabbirdTextureServiceV1& textures, HudIcon icon, Time now) {
        auto path = std::move(pending_->path);
        ReleaseAsset(r);
        if (entries_.size() == 64 && !entries_.contains(path)) {
            const auto oldest = std::ranges::min_element(entries_, {}, [](const auto& entry) { return entry.second.last_used; });
            if (oldest->second.icon.handle.id) textures.release(textures.user, oldest->second.icon.handle);
            entries_.erase(oldest);
        }
        auto& entry = entries_[std::move(path)];
        if (icon.handle.id) {
            entry = Entry{icon, now};
            return;
        }
        // A missed GPU result is temporary. Repeated draws update the LRU
        // timestamp but never postpone the next visible-only retry. Keep the
        // existing single pending request and one queued path.
        constexpr std::array delays{1, 4, 15, 30};
        entry.last_used = now;
        entry.retry_after = now + std::chrono::seconds(delays[entry.failures]);
        if (entry.failures + 1 < delays.size()) ++entry.failures;
    }

    std::map<std::string, Entry, std::less<>> entries_;
    std::optional<Pending> pending_;
    std::optional<native::Root> surface_;
    int surfaceWidth_{}, surfaceHeight_{};
    std::string next_;
    std::size_t failures_{};
    const char* lastFailure_{"none"};
};
} // namespace cabbird::plugins::world_hud
