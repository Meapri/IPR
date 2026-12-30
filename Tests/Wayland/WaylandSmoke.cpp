//
//  Created by the UiUi Linux port on 2026/12/30.
//

// Draws IPR layer trees on a transparent layer-shell panel and an xdg-shell window, and checks the
// output's lifecycle: alpha, idling, detaching and attaching again, resizing and frame pacing.
//
//   ipr_wayland_smoke [--out DIR] [--cache FILE] [--no-cache] [--validation]   every check; captures with grim
//   ipr_wayland_smoke --timing [...]                                           exits after the first frames
//   ipr_wayland_smoke --timing --prepare                                       compiles every pipeline first

#include "Scene/BackdropLayer.h"
#include "Scene/DisplacementMapFilter.h"
#include "Scene/GlassBackgroundFilter.h"
#include "Scene/GlassForegroundFilter.h"
#include "Scene/GradientLayer.h"
#include "Scene/SDFElementLayer.h"
#include "Scene/SDFLayer.h"
#include "Scene/VibrantColorMatrixFilter.h"
#include "Vulkan/LayerRenderer.h"
#include "fractional-scale-v1.h"
#include "viewporter.h"
// The generated header names a parameter `namespace`.
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1.h"
#undef namespace
#include "xdg-shell.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <numbers>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <wayland-client.h>

extern char **environ;

using namespace ipr;

namespace {

using Clock = std::chrono::steady_clock;

double milliseconds(Clock::time_point from, Clock::time_point to = Clock::now()) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

double processCPUMilliseconds() {
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    const auto time = [](const timeval &value) { return value.tv_sec * 1e3 + value.tv_usec / 1e3; };
    return time(usage.ru_utime) + time(usage.ru_stime);
}

/// GPU buffer memory of this process in KiB, from the DRM clients' fdinfo.
uint64_t gpuMemoryKiB() {
    std::map<std::string, uint64_t> clients;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fdinfo")) {
        std::ifstream file(entry.path());
        std::string line;
        std::string client;
        uint64_t total = 0;
        while (std::getline(file, line)) {
            char region[64];
            unsigned long long value = 0;
            char unit[8] = "";
            if (line.starts_with("drm-client-id:")) {
                client = line;
            } else if (std::sscanf(line.c_str(), "drm-total-%63[^:]: %llu %7s", region, &value, unit) >= 2 &&
                       !std::strstr(region, "cycles")) {
                total += !std::strcmp(unit, "MiB") ? value * 1024 : !std::strcmp(unit, "KiB") ? value : value / 1024;
            }
        }
        if (!client.empty()) {
            clients[client] = total;
        }
    }
    uint64_t sum = 0;
    for (const auto &[client, total] : clients) {
        sum += total;
    }
    return sum;
}

// MARK: - Scenes

std::shared_ptr<Layer> solid(Rect frame, Color color, double radius = 0) {
    auto layer = std::make_shared<Layer>();
    layer->setFrame(frame);
    layer->setCornerRadius(radius);
    layer->setBackgroundColor(color);
    return layer;
}

/// The opaque, colorful content of the xdg-shell window.
std::shared_ptr<Layer> makeWindowScene() {
    auto root = std::make_shared<Layer>();
    root->setName("WindowRoot");
    auto gradient = std::make_shared<GradientLayer>();
    gradient->setColors({{0.09f, 0.35f, 0.85f, 1}, {0.55f, 0.20f, 0.80f, 1}, {0.98f, 0.55f, 0.25f, 1}});
    gradient->setStartPoint({0, 0});
    gradient->setEndPoint({1, 1});
    root->addSublayer(gradient);
    for (int column = 0; column < 40; ++column) {
        root->addSublayer(solid({column * 48.0, 0, 3, 1400}, {1, 1, 1, 0.55f}));
    }
    return root;
}

void layoutWindowScene(Layer &root, double width, double height) {
    root.setBounds({0, 0, width, height});
    root.sublayers().front()->setFrame({0, 0, width, height});
}

constexpr double kFieldOutset = 24;

/// A field of one rounded rectangle of `size`, reaching `kFieldOutset` beyond it.
std::shared_ptr<SDFLayer> makeField(Size size, double radius, SDFEffect effect, double ovalization = 0) {
    auto field = std::make_shared<SDFLayer>();
    field->setFrame({-kFieldOutset, -kFieldOutset, size.width + 2 * kFieldOutset, size.height + 2 * kFieldOutset});
    field->setCompositesInParent(false);
    field->setEffect(effect);
    auto element = std::make_shared<SDFElementLayer>();
    element->setFrame({kFieldOutset, kFieldOutset, size.width, size.height});
    element->setCornerRadius(radius);
    element->setGradientOvalization(ovalization);
    field->addSublayer(element);
    return field;
}

/// Covers the frame of a field made by `makeField`, in the coordinates of the shape.
void coverField(Layer &layer, Size size) {
    layer.setBounds(
        {-kFieldOutset, -kFieldOutset, size.width + 2 * kFieldOutset, size.height + 2 * kFieldOutset}
    );
    layer.setPosition({size.width / 2, size.height / 2});
}

/// The key and fill lights over a glass contour, as UiUi's GlassLayers and LiquidLens draw them.
std::shared_ptr<Layer> makeHighlight(Size size, double radius, double spread) {
    SDFKeyFillHighlightEffect effect;
    effect.keyHeight = effect.fillHeight = 1;
    effect.keyAngle = 0;
    effect.fillAngle = std::numbers::pi;
    effect.keySpread = effect.fillSpread = spread;
    effect.curvature = 0.75;
    effect.diffuseHeightScale = 8;
    effect.diffuseAmountScale = 0.15;
    effect.diffuseSpreadScale = 0.65;
    auto field = makeField(size, radius, effect);
    field->setCompositesInParent(true);
    auto vibrant = std::make_shared<VibrantColorMatrixFilter>();
    vibrant->setClampLimit(1);
    const float gain = 0.912f - 1.1765f;
    const float r = gain * 0.2126f, g = gain * 0.7152f, b = gain * 0.0722f, chroma = 1.1765f, bias = 0.147f;
    vibrant->setColorMatrix(ColorMatrix{
        chroma + r, g, b, 0, bias, r, chroma + g, b, 0, bias, r, g, chroma + b, 0, bias, 0, 0, 0, 1, 0,
    });
    auto highlight = std::make_shared<Layer>();
    highlight->setFrame({0, 0, size.width, size.height});
    highlight->addSublayer(field);
    highlight->setFilters({vibrant});
    return highlight;
}

/// The regular card glass (UiUi's light "regular" recipe) and a lifted lens (its control lens recipe,
/// in the stage order of LiquidLens: warp, glass, foreground, highlight).
struct PanelScene {
    std::shared_ptr<Layer> root = std::make_shared<Layer>();
    std::shared_ptr<BackdropLayer> cardGlass = std::make_shared<BackdropLayer>();
    std::shared_ptr<Layer> lens = std::make_shared<Layer>();

    static constexpr Size kSize{760, 440};
    static constexpr Size kLens{200, 84};

    PanelScene() {
        root->setName("PanelRoot");
        root->setBounds({0, 0, kSize.width, kSize.height});

        // Beyond the card on the left: what the glass refracts and blurs on the client's side.
        auto backdrop = std::make_shared<Layer>();
        backdrop->setFrame({40, 60, 380, 320});
        backdrop->setCornerRadius(28);
        backdrop->setClipToBounds(true);
        const Color colors[] = {
            {1.00f, 0.23f, 0.19f, 1}, {1.00f, 0.80f, 0.00f, 1}, {0.20f, 0.78f, 0.35f, 1},
            {0.00f, 0.48f, 1.00f, 1}, {0.69f, 0.32f, 0.87f, 1}, {1.00f, 0.58f, 0.00f, 1},
        };
        for (int index = 0; index < 13; ++index) {
            backdrop->addSublayer(solid({index * 30.0, 0, 30, 320}, colors[index % 6]));
        }
        backdrop->addSublayer(solid({120, 90, 140, 140}, {1, 1, 1, 1}, 70));
        root->addSublayer(backdrop);

        // Half-transparent red over nothing: the capture must show half of it over the window.
        root->addSublayer(solid({650, 24, 60, 24}, {1, 0, 0, 0.5f}));

        auto card = std::make_shared<Layer>();
        card->setName("Card");
        const Size cardSize{500, 230};
        card->setFrame({160, 105, cardSize.width, cardSize.height});
        auto contour = makeField(cardSize, 40, SDFOutputEffect{});
        card->addSublayer(contour);
        auto glass = std::make_shared<GlassBackgroundFilter>();
        glass->setShape(contour);
        const double m = cardSize.height;
        glass->setInnerRefraction({-60, 20});
        glass->setBlur({9, {float(-m / 2), -1, 0, 0}, {1, 0.5f, 0.5f, 1}});
        glass->setBlurFill({8, 0, 0.45, 0});
        glass->setFace({{1.03f, 0.2f, 1.2f}, {1, 1, 1, 0.2f}, 1, 0.06});
        glass->setRingShadow({4, 5, 8, 0.06, 1});
        glass->setDropShadow({0.22, 18, 0, 8, {0, 0, 0, 1}});
        glass->setKeyFillHighlight(
            {0.4, 8.0 / 15.0, std::numbers::pi / 2, 106 * std::numbers::pi / 180, 0, 0, 0.75}
        );
        cardGlass->setName("CardGlass");
        coverField(*cardGlass, cardSize);
        cardGlass->setFilters({glass});
        card->addSublayer(cardGlass);
        card->addSublayer(makeHighlight(cardSize, 40, 80 * std::numbers::pi / 180));
        root->addSublayer(card);

        makeLens();
        setLensOffset(0);
        root->addSublayer(lens);
    }

    void makeLens() {
        const double m = kLens.height;
        const double radius = m / 2;
        lens->setName("Lens");
        lens->setBounds({0, 0, kLens.width, kLens.height});
        auto contour = makeField(kLens, radius, SDFOutputEffect{});
        lens->addSublayer(contour);
        SDFGlassDisplacementEffect displacement;
        displacement.height = 11.2;
        displacement.curvature = 1;
        auto map = makeField(kLens, radius, displacement, 0.5);
        lens->addSublayer(map);

        auto warp = std::make_shared<BackdropLayer>();
        warp->setFrame({0, 0, kLens.width, kLens.height});
        auto warpFilter = std::make_shared<DisplacementMapFilter>();
        warpFilter->setMap(map);
        warpFilter->setAmount(9);
        warp->setFilters({warpFilter});
        lens->addSublayer(warp);

        auto glass = std::make_shared<GlassBackgroundFilter>();
        glass->setShape(contour);
        glass->setInnerRefraction({-0.15 * m, 0.1 * m});
        glass->setFace({{1, 0, 1}, {0, 0, 0, 0}, 1, 0});
        glass->setRingShadow({4, 3, 8, 0.1, 0});
        glass->setKeyFillHighlight(
            {0.5, 1, std::numbers::pi / 2, 2 * std::numbers::pi / 3, -2 / 1.5, 0, 0.75}
        );
        auto glassLayer = std::make_shared<BackdropLayer>();
        coverField(*glassLayer, kLens);
        glassLayer->setFilters({glass});
        lens->addSublayer(glassLayer);

        auto foreground = std::make_shared<GlassForegroundFilter>();
        foreground->setShape(contour);
        foreground->setRefractionAmount(0);
        foreground->setAberrationAmount(m / 19);
        foreground->setAberrationHeight(6.6);
        foreground->setAberrationOffset(m / 1.8);
        foreground->setAberrationAngle(-std::numbers::pi / 12);
        foreground->setEdgeStart(-14);
        foreground->setEdgeEnd(0);
        foreground->setEdgeOpacityStart(1);
        foreground->setEdgeOpacityEnd(0);
        auto foregroundLayer = std::make_shared<BackdropLayer>();
        coverField(*foregroundLayer, kLens);
        foregroundLayer->setFilters({foreground});
        lens->addSublayer(foregroundLayer);
        lens->addSublayer(makeHighlight(kLens, radius, 80 * std::numbers::pi / 180));
    }

    void setLensOffset(double x) {
        // At rest it straddles the backdrop's right edge, at x = 420.
        lens->setPosition({420 + x, 220});
    }
};

// MARK: - Wayland

struct Globals {
    wl_display *display = nullptr;
    wl_compositor *compositor = nullptr;
    xdg_wm_base *wmBase = nullptr;
    zwlr_layer_shell_v1 *layerShell = nullptr;
    wp_viewporter *viewporter = nullptr;
    wp_fractional_scale_manager_v1 *fractionalScale = nullptr;
};

const xdg_wm_base_listener kWMBaseListener = {
    .ping = [](void *, xdg_wm_base *base, uint32_t serial) { xdg_wm_base_pong(base, serial); },
};

const wl_registry_listener kRegistryListener = {
    .global = [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
        auto &globals = *static_cast<Globals *>(data);
        const auto bind = [&]<typename T>(T *&slot, const wl_interface &type, uint32_t highest) {
            if (!std::strcmp(interface, type.name)) {
                slot = static_cast<T *>(wl_registry_bind(registry, name, &type, std::min(version, highest)));
            }
        };
        bind(globals.compositor, wl_compositor_interface, 4);
        bind(globals.wmBase, xdg_wm_base_interface, 1);
        bind(globals.layerShell, zwlr_layer_shell_v1_interface, 4);
        bind(globals.viewporter, wp_viewporter_interface, 1);
        bind(globals.fractionalScale, wp_fractional_scale_manager_v1_interface, 1);
    },
    .global_remove = [](void *, wl_registry *, uint32_t) {},
};

/// A `wl_surface` with a role, the output presenting to it and the renderer drawing its layer tree.
class HostSurface {
public:
    HostSurface(Globals &globals, std::shared_ptr<vulkan::Device> device, std::shared_ptr<Layer> root)
        : globals_(globals),
          output(std::make_shared<vulkan::WindowOutput>(*device)),
          renderer(std::move(device)) {
        surface = wl_compositor_create_surface(globals.compositor);
        viewport_ = wp_viewporter_get_viewport(globals.viewporter, surface);
        fractionalScale_ = wp_fractional_scale_manager_v1_get_fractional_scale(globals.fractionalScale, surface);
        static const wp_fractional_scale_v1_listener listener = {
            .preferred_scale = [](void *data, wp_fractional_scale_v1 *, uint32_t scale) {
                auto &self = *static_cast<HostSurface *>(data);
                self.scale = scale / 120.0;
                self.updateSize();
            },
        };
        wp_fractional_scale_v1_add_listener(fractionalScale_, &listener, this);
        renderer.setOutput(output);
        renderer.setLayer(std::move(root));
    }

    ~HostSurface() {
        output->detachWayland();
        if (frameCallback_) {
            wl_callback_destroy(frameCallback_);
        }
        wp_fractional_scale_v1_destroy(fractionalScale_);
        wp_viewport_destroy(viewport_);
        if (layerSurface_) {
            zwlr_layer_surface_v1_destroy(layerSurface_);
        }
        if (toplevel_) {
            xdg_toplevel_destroy(toplevel_);
            xdg_surface_destroy(xdgSurface_);
        }
        wl_surface_destroy(surface);
    }

    HostSurface(const HostSurface &) = delete;
    HostSurface &operator=(const HostSurface &) = delete;

    void becomePanel(int32_t panelWidth, int32_t panelHeight) {
        width = panelWidth;
        height = panelHeight;
        layerSurface_ = zwlr_layer_shell_v1_get_layer_surface(
            globals_.layerShell, surface, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "ipr-wayland-smoke"
        );
        static const zwlr_layer_surface_v1_listener listener = {
            .configure = [](void *data, zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h) {
                zwlr_layer_surface_v1_ack_configure(layer, serial);
                static_cast<HostSurface *>(data)->configure(int32_t(w), int32_t(h));
            },
            .closed = [](void *data, zwlr_layer_surface_v1 *) { static_cast<HostSurface *>(data)->closed = true; },
        };
        zwlr_layer_surface_v1_add_listener(layerSurface_, &listener, this);
        zwlr_layer_surface_v1_set_size(layerSurface_, uint32_t(width), uint32_t(height));
        zwlr_layer_surface_v1_set_exclusive_zone(layerSurface_, -1);
        wl_surface_commit(surface);
    }

    void becomeWindow(int32_t windowWidth, int32_t windowHeight) {
        width = windowWidth;
        height = windowHeight;
        xdgSurface_ = xdg_wm_base_get_xdg_surface(globals_.wmBase, surface);
        static const xdg_surface_listener surfaceListener = {
            .configure = [](void *data, xdg_surface *xdg, uint32_t serial) {
                auto &self = *static_cast<HostSurface *>(data);
                xdg_surface_ack_configure(xdg, serial);
                self.configure(self.pendingWidth_, self.pendingHeight_);
            },
        };
        xdg_surface_add_listener(xdgSurface_, &surfaceListener, this);
        toplevel_ = xdg_surface_get_toplevel(xdgSurface_);
        static const xdg_toplevel_listener toplevelListener = {
            .configure = [](void *data, xdg_toplevel *, int32_t w, int32_t h, wl_array *) {
                auto &self = *static_cast<HostSurface *>(data);
                self.pendingWidth_ = w;
                self.pendingHeight_ = h;
            },
            .close = [](void *data, xdg_toplevel *) { static_cast<HostSurface *>(data)->closed = true; },
            .configure_bounds = nullptr,
            .wm_capabilities = nullptr,
        };
        xdg_toplevel_add_listener(toplevel_, &toplevelListener, this);
        xdg_toplevel_set_title(toplevel_, "IPR Wayland smoke");
        xdg_toplevel_set_app_id(toplevel_, "ipr-wayland-smoke");
        wl_surface_commit(surface);
    }

    void resizePanel(int32_t panelWidth, int32_t panelHeight) {
        zwlr_layer_surface_v1_set_size(layerSurface_, uint32_t(panelWidth), uint32_t(panelHeight));
        wl_surface_commit(surface);
    }

    /// Takes the surface off screen as a host hides a panel.
    void hide() {
        output->detachWayland();
        configured = false;
        wl_surface_attach(surface, nullptr, 0, 0);
        wl_surface_commit(surface);
    }

    /// An unmapped surface starts over with a commit without a buffer; its configure attaches it.
    void show() {
        if (layerSurface_) {
            zwlr_layer_surface_v1_set_size(layerSurface_, uint32_t(width), uint32_t(height));
        }
        wl_surface_commit(surface);
    }

    /// Draws a frame if one is pending and the compositor is ready for one.
    void render() {
        if (!output->isAttached() || frameCallback_ || !renderer.needsRedraw()) {
            return;
        }
        wp_viewport_set_destination(viewport_, width, height);
        frameCallback_ = wl_surface_frame(surface);
        static const wl_callback_listener listener = {
            .done = [](void *data, wl_callback *callback, uint32_t) {
                static_cast<HostSurface *>(data)->frameCallback_ = nullptr;
                wl_callback_destroy(callback);
            },
        };
        wl_callback_add_listener(frameCallback_, &listener, this);
        const auto start = Clock::now();
        const bool drawn = renderer.renderIfNeeded();
        lastFrameMS = milliseconds(start);
        if (!drawn) {
            // Nothing was committed, so the callback would never fire.
            wl_callback_destroy(frameCallback_);
            frameCallback_ = nullptr;
        }
    }

    bool settled() const {
        return output->isAttached() && !frameCallback_ && !renderer.needsRedraw() && output->presentedFrameCount() > 0;
    }

    wl_surface *surface = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    double scale = 1;
    bool configured = false;
    bool closed = false;
    double lastFrameMS = 0;
    std::function<void(double, double)> layout;

private:
    Globals &globals_;

public:
    std::shared_ptr<vulkan::WindowOutput> output;
    vulkan::LayerRenderer renderer;

private:
    void configure(int32_t w, int32_t h) {
        width = w > 0 ? w : width;
        height = h > 0 ? h : height;
        configured = true;
        updateSize();
    }

    void updateSize() {
        if (!configured) {
            return;
        }
        if (layout) {
            layout(width, height);
        }
        renderer.setRenderScale(scale);
        const auto pixels = [&](int32_t length) { return int32_t(std::lround(length * scale)); };
        if (!output->attachWayland(globals_.display, surface, pixels(width), pixels(height))) {
            std::fprintf(stderr, "attachWayland failed\n");
            closed = true;
        }
    }

    wp_viewport *viewport_ = nullptr;
    wp_fractional_scale_v1 *fractionalScale_ = nullptr;
    zwlr_layer_surface_v1 *layerSurface_ = nullptr;
    xdg_surface *xdgSurface_ = nullptr;
    xdg_toplevel *toplevel_ = nullptr;
    wl_callback *frameCallback_ = nullptr;
    int32_t pendingWidth_ = 0;
    int32_t pendingHeight_ = 0;
};

// MARK: - Checks

struct Session {
    Globals globals;
    std::vector<HostSurface *> surfaces;
    unsigned failures = 0;

    void check(bool condition, const std::string &what) {
        std::printf("%s  %s\n", condition ? "ok  " : "FAIL", what.c_str());
        std::fflush(stdout);
        failures += condition ? 0 : 1;
    }

    /// Runs the event loop until `done` holds or the time is over; renders only what was requested.
    bool runUntil(const std::function<bool()> &done, int timeoutMS) {
        const auto start = Clock::now();
        while (true) {
            wl_display_dispatch_pending(globals.display);
            for (HostSurface *surface : surfaces) {
                surface->render();
            }
            if (done()) {
                return true;
            }
            const int remaining = timeoutMS - int(milliseconds(start));
            if (remaining <= 0 || wl_display_get_error(globals.display)) {
                return false;
            }
            while (wl_display_prepare_read(globals.display) != 0) {
                wl_display_dispatch_pending(globals.display);
            }
            wl_display_flush(globals.display);
            pollfd descriptor{wl_display_get_fd(globals.display), POLLIN, 0};
            if (::poll(&descriptor, 1, remaining) > 0) {
                wl_display_read_events(globals.display);
            } else {
                wl_display_cancel_read(globals.display);
            }
        }
    }

    void run(int durationMS) {
        runUntil([] { return false; }, durationMS);
    }

    bool settle() {
        const auto settled = [this] {
            return std::all_of(surfaces.begin(), surfaces.end(), [](const HostSurface *surface) {
                return surface->settled();
            });
        };
        // The first configure may be followed by the fractional scale.
        const bool first = runUntil(settled, 5000);
        run(250);
        return first && runUntil(settled, 5000);
    }

    void capture(const std::filesystem::path &path) {
        const std::string target = path.string();
        const char *arguments[] = {"grim", target.c_str(), nullptr};
        pid_t child = 0;
        int status = -1;
        if (posix_spawnp(&child, "grim", nullptr, nullptr, const_cast<char *const *>(arguments), environ) == 0) {
            while (waitpid(child, &status, WNOHANG) == 0) {
                run(20);
            }
        }
        check(status == 0, "captured " + target);
    }
};

const char *name(VkCompositeAlphaFlagBitsKHR alpha) {
    switch (alpha) {
        case VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR: return "PRE_MULTIPLIED";
        case VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR: return "POST_MULTIPLIED";
        case VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR: return "OPAQUE";
        default: return "INHERIT";
    }
}

} // namespace

int main(int argc, char **argv) {
    std::filesystem::path out = ".";
    vulkan::Device::Options options;
    bool timing = false;
    bool prepares = false;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--out" && index + 1 < argc) {
            out = argv[++index];
        } else if (argument == "--cache" && index + 1 < argc) {
            options.pipelineCachePath = argv[++index];
        } else if (argument == "--no-cache") {
            options.pipelineCachePath.clear();
        } else if (argument == "--validation") {
            options.enablesValidation = true;
        } else if (argument == "--timing") {
            timing = true;
        } else if (argument == "--prepare") {
            prepares = true;
        } else {
            std::fprintf(stderr, "unknown argument %s\n", argument.c_str());
            return 2;
        }
    }

    const auto launch = Clock::now();
    Session session;
    Globals &globals = session.globals;
    globals.display = wl_display_connect(nullptr);
    if (!globals.display) {
        std::fprintf(stderr, "no Wayland display\n");
        return 2;
    }
    wl_registry *registry = wl_display_get_registry(globals.display);
    wl_registry_add_listener(registry, &kRegistryListener, &globals);
    wl_display_roundtrip(globals.display);
    if (!globals.compositor || !globals.wmBase || !globals.layerShell || !globals.viewporter || !globals.fractionalScale) {
        std::fprintf(stderr, "the compositor lacks a required protocol\n");
        return 2;
    }
    xdg_wm_base_add_listener(globals.wmBase, &kWMBaseListener, nullptr);

    const auto deviceStart = Clock::now();
    std::shared_ptr<vulkan::Device> device = vulkan::Device::create(options);
    const double deviceMS = milliseconds(deviceStart);
    if (!device) {
        return 2;
    }
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device->physicalDevice(), &properties);

    int result = 0;
    {
        PanelScene panelScene;
        auto windowScene = makeWindowScene();
        HostSurface window(globals, device, windowScene);
        auto ownedPanel = std::make_unique<HostSurface>(globals, device, panelScene.root);
        HostSurface &panel = *ownedPanel;
        window.layout = [&](double width, double height) { layoutWindowScene(*windowScene, width, height); };

        double prepareMS = 0;
        if (prepares) {
            const auto start = Clock::now();
            panel.renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM);
            prepareMS = milliseconds(start);
        }

        if (timing) {
            // The panel alone, as a launching shell component.
            session.surfaces = {&panel};
            const auto start = Clock::now();
            panel.becomePanel(int32_t(PanelScene::kSize.width), int32_t(PanelScene::kSize.height));
            const bool presented = session.runUntil([&] { return panel.output->presentedFrameCount() > 0; }, 20000);
            std::printf(
                "timing cache=%s device=%.1fms prepare=%.1fms surface=%.1fms firstFrame=%.1fms launchToPresent=%.1fms%s\n",
                device->loadedPipelineCache() ? "warm" : "cold",
                deviceMS,
                prepareMS,
                milliseconds(start) - panel.lastFrameMS,
                panel.lastFrameMS,
                milliseconds(launch),
                presented ? "" : " NOT PRESENTED"
            );
            result = presented ? 0 : 1;
        } else {
            std::printf(
                "device %s, Vulkan %u.%u.%u, validation %s, shaderFloat16 %s, present fences %s, pipeline cache %s\n",
                properties.deviceName,
                VK_API_VERSION_MAJOR(properties.apiVersion),
                VK_API_VERSION_MINOR(properties.apiVersion),
                VK_API_VERSION_PATCH(properties.apiVersion),
                device->enablesValidation() ? "on" : "off",
                device->capabilities().supportsShaderFloat16 ? "on" : "off",
                device->capabilities().supportsPresentationFences ? "on" : "off",
                device->loadedPipelineCache() ? "loaded" : "empty"
            );

            const uint64_t baselineKiB = gpuMemoryKiB();
            session.surfaces = {&window};
            window.becomeWindow(1200, 760);
            session.check(session.settle(), "the xdg-shell window draws");
            const uint64_t windowKiB = gpuMemoryKiB();
            session.capture(out / "window-only.png");

            session.surfaces = {&window, &panel};
            panel.becomePanel(int32_t(PanelScene::kSize.width), int32_t(PanelScene::kSize.height));
            session.check(session.settle(), "the layer-shell panel draws");
            std::printf(
                "panel %dx%d at %.3g: %ux%u px, %zu images, alpha %s, present mode %d; window %ux%u px\n",
                panel.width, panel.height, panel.scale,
                panel.output->pixelSize().width, panel.output->pixelSize().height,
                panel.output->swapchainImageCount(), name(panel.output->compositeAlpha()),
                int(panel.output->presentMode()),
                window.output->pixelSize().width, window.output->pixelSize().height
            );
            session.check(
                panel.output->compositeAlpha() == VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                "the panel's swapchain is PRE_MULTIPLIED"
            );
            session.check(panel.output->presentMode() == VK_PRESENT_MODE_FIFO_KHR, "the default present mode is FIFO");
            session.check(panel.scale == 1.5, "the fractional scale is 1.5");
            const uint64_t shownKiB = gpuMemoryKiB();
            session.capture(out / "smoke.png");

            const auto totalFrames = [&] {
                return panel.output->presentedFrameCount() + window.output->presentedFrameCount();
            };
            const auto idle = [&](int durationMS, const std::string &what) {
                const uint64_t frames = totalFrames();
                const double cpu = processCPUMilliseconds();
                session.run(durationMS);
                std::printf(
                    "idle %d ms: %llu frames, %.2f ms CPU\n",
                    durationMS, (unsigned long long)(totalFrames() - frames), processCPUMilliseconds() - cpu
                );
                session.check(totalFrames() == frames, what);
            };
            idle(2000, "no frames while idle");

            // Hiding.
            panel.hide();
            wl_display_flush(globals.display);
            const uint64_t hiddenKiB = gpuMemoryKiB();
            session.check(
                !panel.output->isAttached() && panel.output->swapchainImageCount() == 0,
                "detachWayland leaves no swapchain"
            );
            session.surfaces = {&window, &panel};
            panelScene.setLensOffset(1);
            session.check(!panel.renderer.renderIfNeeded(), "a detached output draws nothing");
            panelScene.setLensOffset(0);
            idle(1000, "no frames while hidden");
            session.capture(out / "hidden.png");

            panel.show();
            session.check(session.settle(), "the panel draws after attachWayland");
            session.capture(out / "reattached.png");
            for (int cycle = 0; cycle < 8; ++cycle) {
                panel.hide();
                session.run(30);
                panel.show();
                session.settle();
            }
            panel.hide();
            const uint64_t cycledKiB = gpuMemoryKiB();
            std::printf(
                "GPU memory: device %.1f MiB, window %.1f MiB, with panel %.1f MiB, panel hidden %.1f MiB, after 9 cycles %.1f MiB\n",
                baselineKiB / 1024.0, windowKiB / 1024.0, shownKiB / 1024.0, hiddenKiB / 1024.0, cycledKiB / 1024.0
            );
            session.check(cycledKiB <= hiddenKiB + 512, "attach cycles do not grow GPU memory");
            panel.show();
            session.check(session.settle(), "the panel draws after 9 cycles");

            // The compositor draws the card's glass: the client skips it and keeps the lens.
            const auto describe = [&](const char *label) {
                const FrameMetrics &metrics = panel.renderer.frameMetrics();
                std::printf(
                    "%s: %llu backdrop captures (%llu px), %llu filter applications, %llu composite passes\n",
                    label,
                    (unsigned long long)metrics.backdropCaptures,
                    (unsigned long long)metrics.backdropCapturePixels,
                    (unsigned long long)metrics.filterApplications,
                    (unsigned long long)metrics.compositePasses
                );
                return metrics;
            };
            panel.renderer.setNeedsRedraw();
            session.settle();
            const FrameMetrics clientGlass = describe("client card glass");
            panelScene.cardGlass->setEnabled(false);
            session.settle();
            panel.renderer.setNeedsRedraw();
            session.settle();
            const FrameMetrics compositorGlass = describe("compositor card glass");
            session.capture(out / "compositor-glass.png");
            session.check(
                compositorGlass.backdropCapturePixels < clientGlass.backdropCapturePixels &&
                    compositorGlass.backdropCaptures > 0,
                "a disabled card backdrop skips its glass and keeps the lens's"
            );
            panelScene.cardGlass->setEnabled(true);
            session.settle();

            // Resizing.
            panel.resizePanel(900, 500);
            session.check(
                session.runUntil([&] { return panel.width == 900; }, 2000) && session.settle() &&
                    panel.output->pixelSize().width == 1350 && panel.output->pixelSize().height == 750,
                "resizeWayland replaces the swapchain at the new size"
            );
            panel.resizePanel(int32_t(PanelScene::kSize.width), int32_t(PanelScene::kSize.height));
            session.runUntil([&] { return panel.width == int32_t(PanelScene::kSize.width); }, 2000);
            session.settle();

            // Animation, one frame per frame callback.
            for (const VkPresentModeKHR mode : {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) {
                panel.output->setPresentMode(mode);
                const uint64_t first = panel.output->presentedFrameCount();
                const double cpu = processCPUMilliseconds();
                const auto start = Clock::now();
                double longest = 0;
                double sum = 0;
                uint64_t seen = first;
                session.runUntil(
                    [&] {
                        const uint64_t frames = panel.output->presentedFrameCount();
                        if (frames != seen) {
                            seen = frames;
                            // The first frame after a mode change creates the swapchain.
                            if (frames > first + 1) {
                                longest = std::max(longest, panel.lastFrameMS);
                                sum += panel.lastFrameMS;
                            }
                        }
                        panelScene.setLensOffset(140 * std::sin(double(frames - first + 1) * 0.08));
                        return frames - first >= 120;
                    },
                    6000
                );
                const uint64_t frames = panel.output->presentedFrameCount() - first;
                std::printf(
                    "animation %s (%zu images): %llu frames in %.0f ms, %.2f ms mean and %.2f ms longest renderIfNeeded, %.2f ms CPU per frame\n",
                    panel.output->presentMode() == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "MAILBOX",
                    panel.output->swapchainImageCount(),
                    (unsigned long long)frames, milliseconds(start), sum / std::max<double>(1, double(frames) - 1),
                    longest, (processCPUMilliseconds() - cpu) / std::max<double>(1, double(frames))
                );
                session.check(frames >= 120 && panel.output->presentMode() == mode, "the lens animates");
            }
            panel.output->setPresentMode(VK_PRESENT_MODE_FIFO_KHR);
            panelScene.setLensOffset(0);
            session.settle();
            idle(1000, "no frames after an animation ends");

            session.check(!panel.closed && !window.closed && !wl_display_get_error(globals.display), "no protocol error");
            // What a hidden panel still costs is what its device-wide pools and pipelines hold.
            session.surfaces = {&window};
            const uint64_t shownAgainKiB = gpuMemoryKiB();
            panel.hide();
            const uint64_t hiddenAgainKiB = gpuMemoryKiB();
            ownedPanel.reset();
            std::printf(
                "GPU memory: with panel %.1f MiB, hidden %.1f MiB, renderer destroyed %.1f MiB\n",
                shownAgainKiB / 1024.0, hiddenAgainKiB / 1024.0, gpuMemoryKiB() / 1024.0
            );
            session.check(device->savePipelineCache() || options.pipelineCachePath.empty(), "the pipeline cache is saved");
        }
    }
    device->waitUntilIdle();
    const uint64_t issues = device->validationIssueCount();
    if (device->enablesValidation()) {
        session.check(issues == 0, "no validation issues (" + std::to_string(issues) + ")");
    }
    device.reset();
    wl_registry_destroy(registry);
    wl_display_disconnect(globals.display);
    if (!timing) {
        std::printf("%u failures\n", session.failures);
    }
    return result || session.failures ? 1 : 0;
}
