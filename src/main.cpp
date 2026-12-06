#include "background_loader.hpp"
#include "cache.hpp"
#include "catalogue.hpp"
#include "charts.hpp"
#include "navigation.hpp"
#include "noaa.hpp"
#include "noaa_raster.hpp"
#include "noaa_view_loader.hpp"
#include "png_snapshot.hpp"
#include "preparation_pool.hpp"
#include "relief_loader.hpp"
#include "renderer.hpp"

#include <portrayal_dates.hpp>

#include <SDL.h>
#include <SDL_vulkan.h>

#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {

using chart::Navigation;
using chart::Point;

enum class Portrayal { noaa, native };

struct Options {
    chart::ChartSources sources;
    chart::RendererOptions rendering;
    std::optional<Portrayal> portrayal;
    std::optional<chart::NoaaArea> view;
    std::optional<double> rotation;
    std::optional<double> tilt;
    std::filesystem::path snapshot;
    int width{1280};
    int height{800};
    int frames{};
    std::optional<unsigned> preparationJobs;
    bool prepareOnly{};
    bool prepareCatalogue{};
    bool help{};
    bool explicitSize{};
};

constexpr std::string_view usage =
    "NOAA ENC Chartplotter\n"
    "Usage: chartplotter [--area WEST,SOUTH,EAST,NORTH] [--cell CELL]...\n"
    "                    [--cache-dir DIR] [--refresh | --offline] [--portrayal noaa|native]\n"
    "                    [--view WEST,SOUTH,EAST,NORTH] [--rotation DEGREES] [--tilt DEGREES]\n"
    "                    [--catalogue FILE] [--prepare-catalogue]\n"
    "                    [--prepare-only] [--size WIDTHxHEIGHT] [--frames N] [--snapshot FILE.png]\n"
    "                    [INPUT.000 | INPUT.zip | DIRECTORY]...\n"
    "\n"
    "An interactive launch without chart inputs reopens the last NOAA view, if saved.\n"
    "The initial default cell is US5NYCBG (New York Lower Bay).\n"
    "--area selects overlapping NOAA cells from longitude/latitude bounds in degrees.\n"
    "--view frames longitude/latitude bounds without adding a margin or selecting cells.\n"
    "Charts are downloaded and prepared in the background, then shown as they become ready.\n"
    "Repeat --cell to select multiple NOAA cells. --refresh downloads their latest ZIPs.\n"
    "Vulkan draws prepared ENC vectors by default.\n"
    "--portrayal noaa enables downloads of rendered NOAA ENC Viewer images.\n"
    "--portrayal native requires the IHO catalogue for vector portrayal.\n"
    "--catalogue uses a local copy of the pinned IHO portrayal ZIP.\n"
    "--prepare-catalogue downloads the IHO catalogue if needed, compiles its rules and\n"
    "  builds every palette's symbol atlas, then exits. Later runs need no network for portrayal.\n"
    "--offline uses downloaded charts and local inputs without network access.\n"
    "--prepare-only builds the cache without opening a window.\n"
    "--snapshot writes a PNG of the rendered Vulkan frame after chart preparation and exits.\n"
    "Drag to pan, scroll or pinch to zoom, Home to fit, F11 for fullscreen and Esc to exit.\n"
    "Q/E rotate, W/S tilt, and R returns to a level north-up view.\n"
    "Right-drag or drag three fingers horizontally to rotate and vertically to tilt.\n"
    "--rotation sets clockwise rotation. --tilt sets the angle from overhead (0 to 80 degrees).\n"
    "Above 60 degrees, the relief view shows selected place names and nonoverlapping buoys at close zoom.\n"
    "\nNative portrayal options\n"
    "  --palette day|dusk|night\n"
    "  --safety-depth M --safety-contour M --shallow-contour M --deep-contour M\n"
    "  --depth-shades 2|4 --shallow-pattern on|off --contour-labels on|off\n"
    "  --symbols traditional|simplified (default traditional)\n"
    "  --boundaries symbolized|plain\n"
    "  --data-quality on|off --shallow-water-dangers on|off\n"
    "  --date-range YYYY-MM-DD,YYYY-MM-DD\n"
    "  --label-scale PERCENT    Limit text visibility to closer zooms (0–100, default 100)\n"
    "  --soundings on|off       Show depth soundings (default on)\n"
    "\nPerformance options\n"
    "  --profile                 Report preparation workers and Vulkan timings and allocations\n"
    "  --msaa 1|2|4              Maximum sample count (automatic defaults to 4 for charts, 1 for relief)\n"
    "  --gpu-cache-mib MIB       GPU geometry cache target (default 128)\n"
    "  --present fifo|mailbox    Queue frames in order (default) or show the newest at each refresh\n"
    "  --download-jobs COUNT     Concurrent NOAA downloads (1–8, default 4)\n"
    "  --prepare-jobs COUNT      Limit CPU workers shared by ENC and relief preparation\n"
    "  --prefetch-nm RADIUS      Nearby ENC and relief download radius (0–500, default 200)\n";

int integer(std::string_view input, std::string_view option, int minimum, int maximum) {
    int result{};
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() ||
        result < minimum || result > maximum) {
        throw std::invalid_argument("Invalid value for " + std::string(option));
    }
    return result;
}

double depth(std::string_view input, std::string_view option) {
    double result{};
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() ||
        !std::isfinite(result) || result < 0 || result > 100000000.0) {
        throw std::invalid_argument(std::string(option) + " requires a depth between 0 and 100000000 metres");
    }
    return result == 0.0 ? 0.0 : result;
}

double angle(std::string_view input, std::string_view option) {
    double result{};
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() || !std::isfinite(result)) {
        throw std::invalid_argument(std::string(option) + " requires a finite angle in degrees");
    }
    return result;
}

bool selection(std::string_view input, std::string_view option, std::string_view enabled = "on",
               std::string_view disabled = "off") {
    if (input == enabled) {
        return true;
    }
    if (input == disabled) {
        return false;
    }
    throw std::invalid_argument(std::string(option) + " requires " + std::string(enabled) + " or " +
                                std::string(disabled));
}

chart::PortrayalDateRange dateRange(std::string_view input) {
    if (input.size() == 21 && input[10] == ',') {
        const auto first = chart::parse_portrayal_date(input.substr(0, 10));
        const auto last = chart::parse_portrayal_date(input.substr(11, 10));
        if (first && last && *first <= *last) {
            return {*first, *last};
        }
    }
    throw std::invalid_argument("--date-range requires YYYY-MM-DD,YYYY-MM-DD in chronological order");
}

chart::ChartPalette palette(std::string_view name) {
    if (name == "day") return chart::ChartPalette::day;
    if (name == "dusk") return chart::ChartPalette::dusk;
    if (name == "night") return chart::ChartPalette::night;
    throw std::invalid_argument("--palette requires day, dusk or night");
}

bool hasSources(const chart::ChartSources& sources) {
    return sources.area || !sources.noaaCells.empty() || !sources.localInputs.empty();
}

Options parse(int argc, char** argv) {
    Options options;
    bool positional = false;
    bool nativeOptions = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view input = argv[i];
        const auto separator = !positional && input.starts_with("--") ? input.find('=') : std::string_view::npos;
        const auto argument = input.substr(0, separator);
        bool usedInlineValue = false;
        auto next = [&]() -> std::string_view {
            if (separator != std::string_view::npos) {
                usedInlineValue = true;
                const auto value = input.substr(separator + 1);
                if (value.empty()) {
                    throw std::invalid_argument("Missing value for " + std::string(argument));
                }
                return value;
            }
            if (i + 1 == argc || std::string_view(argv[i + 1]).starts_with("--")) {
                throw std::invalid_argument("Missing value for " + std::string(argument));
            }
            return argv[++i];
        };
        auto nativeValue = [&] {
            nativeOptions = true;
            return next();
        };

        if (positional || !argument.starts_with('-')) {
            options.sources.localInputs.emplace_back(argument);
        } else if (argument == "--") {
            positional = true;
        } else if (argument == "--help" || argument == "-h") {
            options.help = true;
        } else if (argument == "--cache-dir") {
            options.sources.cacheDirectory = next();
        } else if (argument == "--cell") {
            options.sources.noaaCells.emplace_back(next());
        } else if (argument == "--area") {
            options.sources.area = chart::parseNoaaArea(next());
        } else if (argument == "--view") {
            const auto extent = next();
            try {
                options.view = chart::parseNoaaArea(extent);
            } catch (const std::invalid_argument&) {
                throw std::invalid_argument("--view requires valid WEST,SOUTH,EAST,NORTH bounds in degrees");
            }
        } else if (argument == "--rotation") {
            options.rotation = std::remainder(angle(next(), argument), 360.0);
        } else if (argument == "--tilt") {
            const auto tilt = angle(next(), argument);
            if (tilt < 0 || tilt > chart::maximumViewTilt) {
                throw std::invalid_argument("--tilt requires an angle from 0 to 80 degrees");
            }
            options.tilt = tilt;
        } else if (argument == "--portrayal") {
            const auto value = next();
            if (value == "noaa") {
                options.portrayal = Portrayal::noaa;
            } else if (value == "native") {
                options.portrayal = Portrayal::native;
            } else {
                throw std::invalid_argument("--portrayal requires noaa or native");
            }
        } else if (argument == "--catalogue") {
            options.sources.catalogue = nativeValue();
        } else if (argument == "--palette") {
            options.sources.portrayal.palette = palette(nativeValue());
        } else if (argument == "--safety-depth") {
            options.sources.portrayal.safety_depth = depth(nativeValue(), argument);
        } else if (argument == "--safety-contour") {
            options.sources.portrayal.safety_contour = depth(nativeValue(), argument);
        } else if (argument == "--shallow-contour") {
            options.sources.portrayal.shallow_contour = depth(nativeValue(), argument);
        } else if (argument == "--deep-contour") {
            options.sources.portrayal.deep_contour = depth(nativeValue(), argument);
        } else if (argument == "--depth-shades") {
            options.sources.portrayal.two_shades = selection(nativeValue(), argument, "2", "4");
        } else if (argument == "--shallow-pattern") {
            options.sources.portrayal.shallow_pattern = selection(nativeValue(), argument);
        } else if (argument == "--contour-labels") {
            options.sources.portrayal.show_contour_labels = selection(nativeValue(), argument);
        } else if (argument == "--symbols") {
            options.sources.portrayal.simplified_symbols = selection(nativeValue(), argument, "simplified", "traditional");
        } else if (argument == "--boundaries") {
            options.sources.portrayal.plain_boundaries = selection(nativeValue(), argument, "plain", "symbolized");
        } else if (argument == "--data-quality") {
            options.sources.portrayal.data_quality = selection(nativeValue(), argument);
        } else if (argument == "--shallow-water-dangers") {
            options.sources.portrayal.shallow_water_dangers = selection(nativeValue(), argument);
        } else if (argument == "--date-range") {
            options.sources.portrayal.date_range = dateRange(nativeValue());
        } else if (argument == "--label-scale") {
            options.sources.portrayal.labelScale = integer(nativeValue(), argument, 0, 100);
        } else if (argument == "--soundings") {
            options.sources.portrayal.showSoundings = selection(nativeValue(), argument);
        } else if (argument == "--msaa") {
            const auto samples = integer(next(), argument, 1, 4);
            if (samples == 3) throw std::invalid_argument("--msaa requires 1, 2 or 4");
            options.rendering.samples = samples;
        } else if (argument == "--gpu-cache-mib") {
            options.rendering.cacheMiB = integer(next(), argument, 8, 2048);
        } else if (argument == "--present") {
            const auto mode = next();
            if (mode == "mailbox") {
                options.rendering.mailbox = true;
            } else if (mode == "fifo") {
                options.rendering.mailbox = false;
            } else {
                throw std::invalid_argument("--present requires fifo or mailbox");
            }
        } else if (argument == "--profile") {
            options.rendering.profile = true;
        } else if (argument == "--download-jobs") {
            options.sources.downloadJobs = integer(next(), argument, 1, 8);
        } else if (argument == "--prepare-jobs") {
            options.preparationJobs = integer(next(), argument, 1, std::numeric_limits<int>::max());
        } else if (argument == "--prefetch-nm") {
            options.sources.prefetchNm = integer(next(), argument, 0, 500);
        } else if (argument == "--refresh") {
            options.sources.refresh = true;
        } else if (argument == "--offline") {
            options.sources.offline = true;
        } else if (argument == "--prepare-only") {
            options.prepareOnly = true;
        } else if (argument == "--prepare-catalogue") {
            options.prepareCatalogue = true;
        } else if (argument == "--frames") {
            options.frames = integer(next(), argument, 1, 100000);
        } else if (argument == "--snapshot") {
            options.snapshot = next();
            if (options.snapshot.empty()) {
                throw std::invalid_argument("--snapshot requires an output path");
            }
        } else if (argument == "--size") {
            const auto value = next();
            const auto separator = value.find('x');
            if (separator == std::string_view::npos) {
                throw std::invalid_argument("Window size must be WIDTHxHEIGHT");
            }
            options.width = integer(value.substr(0, separator), argument, 160, 16384);
            options.height = integer(value.substr(separator + 1), argument, 160, 16384);
            options.explicitSize = true;
        } else {
            throw std::invalid_argument("Unknown option " + std::string(argument));
        }
        if (separator != std::string_view::npos && !usedInlineValue) {
            throw std::invalid_argument(std::string(argument) + " does not take a value");
        }
    }

    if (options.sources.refresh && options.sources.offline) {
        throw std::invalid_argument("Choose one of --refresh and --offline");
    }
    if (options.prepareCatalogue &&
        (hasSources(options.sources) || options.prepareOnly || !options.snapshot.empty() || options.sources.refresh)) {
        throw std::invalid_argument("--prepare-catalogue cannot be combined with chart inputs, --refresh, "
                                    "--prepare-only or --snapshot");
    }
    if (options.prepareOnly && !options.snapshot.empty()) {
        throw std::invalid_argument("--snapshot cannot be used with --prepare-only");
    }
    if (nativeOptions) {
        if (options.portrayal == Portrayal::noaa) {
            throw std::invalid_argument("Native portrayal settings require --portrayal native");
        }
        options.portrayal = Portrayal::native;
    }
    options.sources.allowBasicPortrayal = options.portrayal != Portrayal::native;
    if (!options.help && options.sources.cacheDirectory.empty()) {
        options.sources.cacheDirectory = chart::defaultCacheDirectory();
    }
    return options;
}

bool cachedNoaaArchive(const std::filesystem::path& cacheDirectory, const std::string& cell) {
    std::error_code error;
    return std::filesystem::is_regular_file(cacheDirectory / "noaa" / (cell + ".zip"), error);
}

std::string defaultCell(const chart::ChartSources& sources, bool recoverOffline) {
    const std::string initial = "US5NYCBG";
    if (!recoverOffline || !sources.offline || cachedNoaaArchive(sources.cacheDirectory, initial)) return initial;

    namespace fs = std::filesystem;
    std::error_code error;
    std::optional<std::pair<fs::file_time_type, std::string>> newest;
    for (fs::directory_iterator file(sources.cacheDirectory / "noaa", error), end; !error && file != end;
         file.increment(error)) {
        std::error_code infoError;
        if (file->path().extension() != ".zip" || !file->is_regular_file(infoError)) continue;
        const auto cell = file->path().stem().string();
        try {
            if (chart::normalizeNoaaCell(cell) != cell) continue;
        } catch (const std::runtime_error&) {
            continue;
        }
        const auto time = file->last_write_time(infoError);
        const auto candidate = std::pair{time, cell};
        if (!infoError && (!newest || candidate > *newest)) newest = candidate;
    }
    return newest ? newest->second : initial;
}

struct Sdl {
    Sdl() {
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
        SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            throw std::runtime_error(SDL_GetError());
        }
    }
    ~Sdl() { SDL_Quit(); }
};

Point windowSize(SDL_Window* window) {
    int width{};
    int height{};
    SDL_GetWindowSize(window, &width, &height);
    return {static_cast<double>(width), static_cast<double>(height)};
}

struct Finger {
    SDL_TouchID device;
    SDL_FingerID id;
    Point position;
};

Point midpoint(Point a, Point b) {
    return {(a.x + b.x) * 0.5, (a.y + b.y) * 0.5};
}

double distance(Point a, Point b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}

class Interaction {
public:
    Interaction(SDL_Window* window, chart::Bounds home, bool exactView, bool fixedSnapshot,
                std::optional<chart::View> savedHome, double initialRotation, double initialTilt)
        : window_(window), home_(home), savedHome_(savedHome), initialRotation_(initialRotation),
          initialTilt_(initialTilt), exactView_(exactView), fixedSnapshot_(fixedSnapshot) {
        fitHome(windowSize(window_));
    }

    enum class Action { none, redraw, resize, navigate, quit };

    void setHome(chart::Bounds home, bool fit) {
        home_ = home;
        if (fit) {
            fitHome(windowSize(window_));
        }
    }

    Action handle(const SDL_Event& event) {
        if (event.type == SDL_QUIT) {
            return Action::quit;
        }
        if (event.type == SDL_WINDOWEVENT) {
            return windowEvent(event.window.event);
        }
        if (event.type == SDL_KEYDOWN) {
            return key(event.key.keysym.sym, event.key.repeat != 0);
        }
        if (event.type == SDL_MOUSEBUTTONDOWN && event.button.which != SDL_TOUCH_MOUSEID && !dragButton_ &&
            (event.button.button == SDL_BUTTON_LEFT || event.button.button == SDL_BUTTON_RIGHT) &&
            fingers_.empty()) {
            dragButton_ = event.button.button;
            return Action::none;
        }
        if (event.type == SDL_MOUSEBUTTONUP && event.button.which != SDL_TOUCH_MOUSEID &&
            event.button.button == dragButton_) {
            dragButton_ = 0;
            return Action::none;
        }
        if (event.type == SDL_MOUSEMOTION && event.motion.which != SDL_TOUCH_MOUSEID &&
            dragButton_ && (event.motion.state & SDL_BUTTON(dragButton_))) {
            const Point motion{static_cast<double>(event.motion.xrel), static_cast<double>(event.motion.yrel)};
            if (dragButton_ == SDL_BUTTON_RIGHT) {
                orientDrag(motion);
            } else {
                navigation_.pan(motion);
            }
            return Action::navigate;
        }
        if (event.type == SDL_MOUSEWHEEL && event.wheel.which != SDL_TOUCH_MOUSEID && fingers_.empty()) {
            int x{};
            int y{};
#if SDL_VERSION_ATLEAST(2, 26, 0)
            x = event.wheel.mouseX;
            y = event.wheel.mouseY;
#else
            SDL_GetMouseState(&x, &y);
#endif
            const double sign = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0 : 1.0;
            const double steps = sign * event.wheel.preciseY;
            if (steps != 0.0) {
                navigation_.zoom(std::exp2(-steps * 0.25), {static_cast<double>(x), static_cast<double>(y)});
                return Action::navigate;
            }
        }
        if (event.type == SDL_FINGERDOWN || event.type == SDL_FINGERUP || event.type == SDL_FINGERMOTION) {
            return touch(event.tfinger);
        }
        return Action::none;
    }

    chart::View view() const { return navigation_.view(); }

private:
    void fitHome(Point viewport) {
        if (savedHome_) {
            navigation_.restore(*savedHome_, viewport);
        } else {
            navigation_.fit(home_, viewport, exactView_ ? 1.0 : 0.88, initialRotation_, initialTilt_);
        }
    }

    void orientDrag(Point motion) {
        const auto viewport = navigation_.viewport();
        navigation_.orient(180.0 * motion.x / viewport.x, -90.0 * motion.y / viewport.y,
                           {viewport.x * 0.5, viewport.y * 0.5});
    }

    Action windowEvent(Uint8 event) {
        switch (event) {
        case SDL_WINDOWEVENT_CLOSE:
            return Action::quit;
        case SDL_WINDOWEVENT_FOCUS_LOST:
            dragButton_ = 0;
            fingers_.clear();
            return Action::none;
        case SDL_WINDOWEVENT_SIZE_CHANGED:
        case SDL_WINDOWEVENT_DISPLAY_CHANGED:
        case SDL_WINDOWEVENT_RESTORED:
        case SDL_WINDOWEVENT_MAXIMIZED:
            if (fixedSnapshot_) {
                fitHome(windowSize(window_));
            } else {
                navigation_.setViewport(windowSize(window_));
            }
            return Action::resize;
        case SDL_WINDOWEVENT_EXPOSED:
            return Action::redraw;
        default:
            return Action::none;
        }
    }

    Action key(SDL_Keycode pressed, bool repeat) {
        const auto viewport = navigation_.viewport();
        const Point center{viewport.x * 0.5, viewport.y * 0.5};
        const double step = std::min(viewport.x, viewport.y) * 0.12;
        switch (pressed) {
        case SDLK_ESCAPE:
            return Action::quit;
        case SDLK_F11:
            if (repeat) {
                return Action::none;
            }
            if (SDL_SetWindowFullscreen(window_,
                    SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN_DESKTOP ? 0 :
                    SDL_WINDOW_FULLSCREEN_DESKTOP) != 0) {
                std::cerr << "Fullscreen unavailable: " << SDL_GetError() << '\n';
                return Action::none;
            }
            navigation_.setViewport(windowSize(window_));
            return Action::resize;
        case SDLK_HOME:
            fitHome(viewport);
            break;
        case SDLK_MINUS:
        case SDLK_KP_MINUS:
            navigation_.zoom(std::sqrt(2.0), center);
            break;
        case SDLK_EQUALS:
        case SDLK_PLUS:
        case SDLK_KP_PLUS:
            navigation_.zoom(std::numbers::sqrt2 / 2.0, center);
            break;
        case SDLK_LEFT:
            navigation_.pan({step, 0.0});
            break;
        case SDLK_RIGHT:
            navigation_.pan({-step, 0.0});
            break;
        case SDLK_UP:
            navigation_.pan({0.0, step});
            break;
        case SDLK_DOWN:
            navigation_.pan({0.0, -step});
            break;
        case SDLK_q:
            navigation_.orient(-15, 0, center);
            break;
        case SDLK_e:
            navigation_.orient(15, 0, center);
            break;
        case SDLK_w:
            navigation_.orient(0, 5, center);
            break;
        case SDLK_s:
            navigation_.orient(0, -5, center);
            break;
        case SDLK_r: {
            const auto view = navigation_.view();
            navigation_.orient(-view.rotation, -view.tilt, center);
            break;
        }
        default:
            return Action::none;
        }
        return Action::navigate;
    }

    Action touch(const SDL_TouchFingerEvent& event) {
        if (event.touchId == SDL_MOUSE_TOUCHID || !std::isfinite(event.x) || !std::isfinite(event.y) ||
            (!fingers_.empty() && fingers_.front().device != event.touchId)) {
            return Action::none;
        }
        const auto current = std::ranges::find_if(fingers_, [&](const Finger& finger) {
            return finger.device == event.touchId && finger.id == event.fingerId;
        });
        const auto viewport = navigation_.viewport();
        const Point position{event.x, event.y};
        auto pixels = [&](Point normalized) {
            return Point{normalized.x * viewport.x, normalized.y * viewport.y};
        };
        if (event.type == SDL_FINGERDOWN) {
            dragButton_ = 0;
            if (current == fingers_.end()) {
                fingers_.push_back({event.touchId, event.fingerId, position});
            }
            return Action::none;
        }
        if (current == fingers_.end()) {
            return Action::none;
        }
        if (event.type == SDL_FINGERUP) {
            fingers_.erase(current);
            return Action::none;
        }
        if (fingers_.size() == 1) {
            const auto previous = current->position;
            current->position = position;
            navigation_.pan(pixels({position.x - previous.x, position.y - previous.y}));
            return Action::navigate;
        }

        if (fingers_.size() >= 3) {
            const auto previous = current->position;
            current->position = position;
            if (current >= fingers_.begin() + 3) return Action::none;
            // SDL reports one finger per event. This is the change in the
            // centroid of the first three fingers, even during staggered motion.
            orientDrag(pixels({(position.x - previous.x) / 3.0, (position.y - previous.y) / 3.0}));
            return Action::navigate;
        }

        const auto first = pixels(fingers_[0].position);
        const auto second = pixels(fingers_[1].position);
        current->position = position;
        const auto movedFirst = pixels(fingers_[0].position);
        const auto movedSecond = pixels(fingers_[1].position);
        const double before = distance(first, second);
        const double after = distance(movedFirst, movedSecond);
        constexpr double pinchThreshold = 8.0;
        const double factor = before > pinchThreshold && after > pinchThreshold ? before / after : 1.0;
        navigation_.transform(factor, midpoint(first, second), midpoint(movedFirst, movedSecond));
        return Action::navigate;
    }

    SDL_Window* window_;
    chart::Bounds home_;
    std::optional<chart::View> savedHome_;
    double initialRotation_, initialTilt_;
    Navigation navigation_;
    bool exactView_{};
    bool fixedSnapshot_{};
    Uint8 dragButton_{};
    std::vector<Finger> fingers_;
};

struct ChartStats {
    std::size_t cells{};
    std::size_t batches{};
    std::size_t triangles{};

    void add(const chart::Chart& entry) {
        ++cells;
        batches += entry.tiles.size();
        for (const auto& tile : entry.tiles) {
            triangles += tile.vertices.size() / 3;
        }
    }

    void remove(const chart::Chart& entry) {
        --cells;
        batches -= entry.tiles.size();
        for (const auto& tile : entry.tiles) {
            triangles -= tile.vertices.size() / 3;
        }
    }

    void print() const {
        std::cout << "Ready with " << cells << " ENC cell(s), " << batches
                  << " render batches and " << triangles << " triangles" << std::endl;
    }
};

chart::Bounds initialBounds(const std::optional<chart::NoaaArea>& area) {
    if (area) {
        const auto lower = chart::mercator(area->west, area->south);
        auto upper = chart::mercator(area->east, area->north);
        if (upper.x < lower.x) {
            upper.x += chart::worldWidth;
        }
        return {lower.x, lower.y, upper.x, upper.y};
    }
    constexpr double halfWorld = chart::worldWidth * 0.5;
    return {-halfWorld, -halfWorld, halfWorld, halfWorld};
}

struct RasterViewport {
    chart::Bounds bounds;
    std::uint32_t width;
    std::uint32_t height;
};

RasterViewport rasterViewport(chart::View view, Point logical, int drawableWidth, int drawableHeight) {
    const auto bounds = chart::viewportBounds(view, logical);
    double imageWidth = drawableWidth;
    double imageHeight = drawableHeight;
    if (view.rotation != 0 || view.tilt != 0) {
        imageWidth *= (bounds.east - bounds.west) / (logical.x * view.metersPerPixel);
        imageHeight *= (bounds.north - bounds.south) / (logical.y * view.metersPerPixel);
    }
    const double scale = std::min({
        1.0, static_cast<double>(chart::maxNoaaRasterEdge) / std::max(imageWidth, imageHeight),
        std::sqrt(static_cast<double>(chart::maxNoaaRasterPixels) / (imageWidth * imageHeight))
    });
    return {bounds, static_cast<std::uint32_t>(std::max(1.0, std::floor(imageWidth * scale))),
            static_cast<std::uint32_t>(std::max(1.0, std::floor(imageHeight * scale)))};
}

void show(const Options& options, chart::PreparationPool& preparation) {
    const Sdl sdl;
    int width = options.width;
    int height = options.height;
    SDL_Rect usable{};
    if (!options.explicitSize && SDL_GetDisplayUsableBounds(0, &usable) == 0) {
        width = std::min(width, std::max(160, usable.w - 32));
        height = std::min(height, std::max(160, usable.h - 48));
    }
    using Window = std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)>;
    Window window(SDL_CreateWindow("NOAA ENC Chartplotter", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                      width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_ALLOW_HIGHDPI |
                      SDL_WINDOW_RESIZABLE), SDL_DestroyWindow);
    if (!window) {
        throw std::runtime_error(SDL_GetError());
    }
    SDL_SetWindowMinimumSize(window.get(), 160, 160);
    const bool batchMode = options.frames != 0 || !options.snapshot.empty();
    const bool nativeSession = !batchMode && options.sources.localInputs.empty() && options.portrayal != Portrayal::noaa;
    const bool resume = nativeSession && !hasSources(options.sources) && !options.view;
    std::error_code catalogError;
    const bool cachedCatalog = std::filesystem::is_regular_file(options.sources.cacheDirectory /
                                                                "noaa" / "catalog-v1.txt", catalogError);
    auto saved = resume ? chart::readNoaaSession(options.sources.cacheDirectory) : std::nullopt;
    auto startupSources = options.sources;
    if (saved) {
        for (const auto& cell : saved->cells) {
            if (cachedNoaaArchive(options.sources.cacheDirectory, cell)) startupSources.noaaCells.push_back(cell);
        }
        if (options.sources.offline && !cachedCatalog && startupSources.noaaCells.empty()) saved.reset();
    }
    const auto& requestedView = options.view ? options.view : options.sources.area;
    auto savedHome = saved ? std::optional{saved->view} : std::nullopt;
    if (savedHome) {
        savedHome->rotation = options.rotation.value_or(savedHome->rotation);
        savedHome->tilt = options.tilt.value_or(savedHome->tilt);
    }
    Interaction interaction(window.get(), initialBounds(requestedView), options.view.has_value(),
                            options.view.has_value() && !options.snapshot.empty(), savedHome,
                            options.rotation.value_or(0), options.tilt.value_or(0));
    std::list<chart::Chart> charts;
    std::vector<chart::Bounds> bounds;
    chart::Renderer renderer(window.get(), options.rendering);
    std::cout << "Vulkan device " << renderer.deviceName() << std::endl;
    const bool followViewport = !batchMode && options.sources.localInputs.empty() &&
        (!options.sources.offline || cachedCatalog);
    if (saved && (cachedCatalog || startupSources.noaaCells.empty())) {
        startupSources.area = chart::noaaViewport(interaction.view(), windowSize(window.get())).area;
    }
    if (!hasSources(startupSources)) startupSources.noaaCells.push_back(defaultCell(startupSources, resume));
    if (followViewport && startupSources.area) {
        startupSources.areaUsageBand = chart::noaaViewport(interaction.view(), windowSize(window.get())).maxUsageBand;
    }
    chart::BackgroundLoader loader(preparation, std::move(startupSources), followViewport, !saved);
    std::optional<chart::ReliefLoader> relief;
    const auto startReliefLoader = [&] {
        const auto type = SDL_RegisterEvents(1);
        if (type == static_cast<Uint32>(-1)) {
            throw std::runtime_error("Could not register elevation data events");
        }
        relief.emplace(preparation, options.sources.cacheDirectory, options.sources.offline, batchMode,
                       options.sources.prefetchNm,
                       [type] {
                           SDL_Event event{};
                           event.type = type;
                           SDL_PushEvent(&event);
                       });
    };
    if (!batchMode || chart::usesRelief(interaction.view())) startReliefLoader();
    std::optional<chart::NoaaViewLoader> noaa;
    if (options.portrayal == Portrayal::noaa) {
        const auto event = SDL_RegisterEvents(1);
        if (event == static_cast<Uint32>(-1)) {
            throw std::runtime_error("Could not register NOAA portrayal events");
        }
        noaa.emplace(options.sources.cacheDirectory, options.sources.offline, options.sources.refresh, event);
    }

    bool running = true;
    bool dirty = true;
    bool moved = false;
    bool finished = false;
    bool initialReady = false;
    bool chartsChanged = false;
    bool rasterPending = false;
    bool official = false;
    bool reportedRasterError = false;
    bool reliefReady = false;
    bool reliefWasActive = false;
    // Rebuilt only when the loaded charts change, not on every frame.
    std::vector<chart::EncReliefCell> encRelief;
    bool encReliefStale = true;
    std::vector<std::shared_ptr<const chart::ReliefMesh>> reliefMeshes;
    ChartStats stats;
    chart::LoadProgress progress;
    std::string error;
    const int targetFrames = std::max(1, options.frames);
    int presented = 0;
    std::string title;
    auto lastSaved = saved;
    bool reportedSaveError = false;
    const auto rememberView = [&] {
        if (!nativeSession || charts.empty()) return;
        const auto view = interaction.view();
        const auto viewport = chart::viewportBounds(view, windowSize(window.get()));
        chart::NoaaSession session{view, {}};
        for (const auto& entry : charts) {
            const auto& bounds = entry.bounds;
            const double shift = std::round((view.center.x - bounds.center().x) / chart::worldWidth) * chart::worldWidth;
            if (viewport.intersects({bounds.west + shift, bounds.south, bounds.east + shift, bounds.north})) {
                session.cells.push_back(entry.name);
                if (session.cells.size() == chart::maxNoaaSessionCells) break;
            }
        }
        if (session.cells.empty()) return;
        std::ranges::sort(session.cells);
        if (lastSaved && view.center.x == lastSaved->view.center.x && view.center.y == lastSaved->view.center.y &&
            view.metersPerPixel == lastSaved->view.metersPerPixel && view.rotation == lastSaved->view.rotation &&
            view.tilt == lastSaved->view.tilt && session.cells == lastSaved->cells) return;
        try {
            chart::writeNoaaSession(options.sources.cacheDirectory, session);
            lastSaved = std::move(session);
        } catch (const std::exception& failure) {
            if (!reportedSaveError) {
                std::cerr << "Could not save NOAA view: " << failure.what() << '\n';
                reportedSaveError = true;
            }
        }
    };
    auto handle = [&](const SDL_Event& event) {
        switch (interaction.handle(event)) {
        case Interaction::Action::quit:
            running = false;
            break;
        case Interaction::Action::resize:
            renderer.resize();
            dirty = true;
            break;
        case Interaction::Action::navigate:
            moved = true;
            [[fallthrough]];
        case Interaction::Action::redraw:
            dirty = true;
            break;
        case Interaction::Action::none:
            break;
        }
    };

    while (running) {
        SDL_Event event{};
        // The worker wakes this loop when a chart or progress update is ready.
        const bool visible = (SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED) == 0;
        if (!dirty || !visible) {
            if (!finished || rasterPending || (batchMode && relief && !reliefReady)) {
                if (SDL_WaitEventTimeout(&event, 250)) {
                    handle(event);
                }
            } else if (SDL_WaitEvent(&event)) {
                handle(event);
            } else {
                throw std::runtime_error(SDL_GetError());
            }
        }
        while (SDL_PollEvent(&event)) {
            handle(event);
        }
        if (!running) {
            break;
        }
        if (auto update = loader.take()) {
            dirty = true;
            for (const auto& cell : update->retiredCells) {
                const auto old = std::ranges::find(charts, cell, &chart::Chart::name);
                if (old != charts.end()) {
                    renderer.removeChart(*old);
                    stats.remove(*old);
                    charts.erase(old);
                    chartsChanged = true;
                    encReliefStale = true;
                }
            }
            for (auto& entry : update->charts) {
                stats.add(entry);
                if (!initialReady) bounds.push_back(entry.bounds);
                renderer.addChart(charts.emplace_back(std::move(entry)));
                chartsChanged = true;
                encReliefStale = true;
            }
            if (!initialReady && !saved && !requestedView && !update->charts.empty()) {
                interaction.setHome(chart::combinedBounds(bounds), !moved);
            }
            if (update->progress) {
                progress = std::move(*update->progress);
            }
            finished = update->finished;
            if (update->finished) {
                error = std::move(update->error);
                rememberView();
                if (stats.cells != 0 && chartsChanged) {
                    stats.print();
                } else if (!initialReady && stats.cells == 0 && error.empty()) {
                    error = "No ENC charts were loaded";
                }
                chartsChanged = false;
                initialReady = true;
                if (!error.empty()) {
                    if (batchMode) {
                        throw std::runtime_error(error);
                    }
                    std::cerr << "chartplotter: " << error << '\n';
                }
            }
        }

        if (SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED) {
            continue;
        }
        const chart::View view = interaction.view();
        const auto logical = windowSize(window.get());
        const bool reliefActive = chart::usesRelief(view);
        if (reliefActive && !relief) startReliefLoader();
        if (followViewport && initialReady) {
            loader.requestViewport(chart::noaaViewport(view, logical));
        }
        if (relief && initialReady) {
            bool meshesChanged = reliefActive != reliefWasActive;
            // ENC relief takes a while to prepare, so start it as the view
            // tilts toward the relief threshold rather than once it crosses.
            const bool reliefSoon = reliefActive || view.tilt > chart::reliefTiltThreshold - 15.0;
            if (reliefSoon && encReliefStale) {
                encRelief.clear();
                for (const auto& entry : charts) {
                    if (!entry.encSource.path.empty()) {
                        encRelief.push_back({entry.name, entry.bounds, entry.encSource,
                                             entry.compilationScale, entry.usageBand});
                    }
                }
                encReliefStale = false;
            }
            if (relief->requestViewport(view, logical, loader.busy(), true,
                                        reliefSoon ? std::span<const chart::EncReliefCell>(encRelief)
                                                   : std::span<const chart::EncReliefCell>{})) {
                reliefReady = false;
            }
            if (auto update = relief->take()) {
                std::vector<std::shared_ptr<const chart::ReliefMesh>> meshes;
                meshes.reserve(update->meshes.size());
                for (auto& entry : update->meshes) meshes.push_back(std::move(entry.second));
                meshesChanged |= reliefMeshes != meshes;
                reliefMeshes = std::move(meshes);
                reliefReady = update->ready;
                dirty |= reliefActive;
            }
            if (meshesChanged && reliefActive) {
                renderer.setRelief(reliefMeshes);
            } else if (!reliefActive && reliefWasActive) {
                renderer.setRelief({});
            }
            reliefWasActive = reliefActive;
        }
        if (noaa && reliefActive) {
            noaa->suspend();
            if (official) renderer.clearRaster();
            rasterPending = false;
            official = false;
        } else if (noaa && (requestedView || !charts.empty())) {
            int drawableWidth{}, drawableHeight{};
            SDL_Vulkan_GetDrawableSize(window.get(), &drawableWidth, &drawableHeight);
            if (drawableWidth > 0 && drawableHeight > 0) {
                const auto [visibleBounds, imageWidth, imageHeight] =
                    rasterViewport(view, logical, drawableWidth, drawableHeight);
                if (noaa->request(visibleBounds, imageWidth, imageHeight)) {
                    rasterPending = true;
                }
            }
            if (auto update = noaa->take()) {
                rasterPending = false;
                dirty = true;
                if (update->raster) {
                    renderer.setRaster(*update->raster);
                    official = true;
                    reportedRasterError = false;
                    if (options.frames != 0) {
                        std::cout << "Using official NOAA ENC Viewer portrayal" << std::endl;
                    }
                } else {
                    if (official) {
                        renderer.clearRaster();
                    }
                    official = false;
                    if (!update->error.empty() && !reportedRasterError) {
                        std::cerr << "NOAA portrayal unavailable: " << update->error << '\n';
                        reportedRasterError = true;
                    }
                }
            }
        }
        if (!dirty) {
            continue;
        }
        const double groundMeters = view.metersPerPixel / std::cosh(view.center.y * (2.0 * std::numbers::pi) /
                                                                    chart::worldWidth);
        std::ostringstream label;
        label << "NOAA ENC Chartplotter | " << std::setprecision(3) << groundMeters << " m/px";
        if (view.rotation != 0 || view.tilt != 0) {
            label << std::fixed << std::setprecision(0) << " | Rotation " << view.rotation << "° | Tilt "
                  << view.tilt << "°";
        }
        if (rasterPending && !options.sources.offline) {
            label << " | Loading NOAA portrayal";
        } else if (official) {
            label << " | NOAA S-52";
        }
        if (reliefActive) {
            if (!reliefMeshes.empty()) label << " | Shaded relief";
            else if (reliefReady) label << " | Relief unavailable";
            else label << " | Loading relief";
        }
        if (!finished) {
            label << " | " << (progress.label.empty() ? "Preparing charts" : progress.label);
            if (progress.total != 0) {
                label << " (" << progress.completed << '/' << progress.total << " complete)";
            }
        } else if (!error.empty()) {
            label << (charts.empty() ? " | Chart loading failed" : " | Some charts could not be loaded");
        }
        if (title != label.str()) {
            title = label.str();
            SDL_SetWindowTitle(window.get(), title.c_str());
        }
        const bool batchFrame = finished && !rasterPending && batchMode && (!reliefActive || reliefReady);
        const bool capturing = batchFrame && presented + 1 == targetFrames && !options.snapshot.empty();
        if (capturing) {
            if (options.portrayal == Portrayal::noaa && !reliefActive && !official) {
                throw std::runtime_error("Official NOAA portrayal is unavailable for the requested snapshot");
            }
            renderer.requestSnapshot();
        }
        if (renderer.draw(view)) {
            dirty = batchFrame;
            if (batchFrame && ++presented == targetFrames) {
                if (capturing) {
                    auto snapshot = renderer.takeSnapshot();
                    if (!snapshot) {
                        throw std::runtime_error("Vulkan did not return the requested snapshot");
                    }
                    chart::writePngSnapshot(options.snapshot, *snapshot);
                    std::cout << "Saved Vulkan snapshot " << options.snapshot << " ("
                              << snapshot->width << 'x' << snapshot->height << ")\n";
                    if (options.view) {
                        const auto extent = rasterViewport(view, windowSize(window.get()), snapshot->width,
                                                           snapshot->height).bounds;
                        std::cout << std::setprecision(std::numeric_limits<double>::max_digits10)
                                  << "Snapshot EPSG:3857 extent " << extent.west << ',' << extent.south
                                  << ',' << extent.east << ',' << extent.north << '\n';
                    }
                }
                if (options.frames != 0) {
                    std::cout << "Presented " << presented << " frame(s)\n";
                }
                return;
            }
        } else {
            // Out-of-date surfaces can briefly have zero drawable extent.
            SDL_Delay(16);
        }
    }
    SDL_HideWindow(window.get());
    loader.cancel();
    if (relief) relief->cancel();
    if (noaa) noaa->cancel();
    rememberView();
    if (!options.snapshot.empty()) {
        throw std::runtime_error("The window closed before the Vulkan snapshot was captured");
    }
}

void prepare(const Options& options, chart::PreparationPool& preparation) {
    ChartStats stats;
    std::vector<chart::Bounds> bounds;
    std::vector<chart::EncReliefCell> encRelief;
    const bool steep = options.tilt.value_or(0) > chart::reliefTiltThreshold;
    auto sources = options.sources;
    if (!hasSources(sources)) sources.noaaCells.push_back(defaultCell(sources, false));
    chart::streamCharts(sources, [&](chart::Chart entry) {
        stats.add(entry);
        bounds.push_back(entry.bounds);
        if (steep && !entry.encSource.path.empty()) {
            encRelief.push_back({entry.name, entry.bounds, std::move(entry.encSource),
                                 entry.compilationScale, entry.usageBand});
        }
    }, {}, {}, &preparation);
    if (stats.cells == 0) {
        throw std::runtime_error("No ENC charts were loaded");
    }
    stats.print();
    if (options.portrayal == Portrayal::noaa || steep) {
        Navigation navigation;
        const Point size{static_cast<double>(options.width), static_cast<double>(options.height)};
        const auto& requestedView = options.view ? options.view : options.sources.area;
        const auto initial = requestedView ? initialBounds(requestedView) : chart::combinedBounds(bounds);
        navigation.fit(initial, size, options.view ? 1.0 : 0.88,
                       options.rotation.value_or(0), options.tilt.value_or(0));
        const auto view = navigation.view();
        if (steep) {
            chart::ReliefLoader relief(preparation, options.sources.cacheDirectory, options.sources.offline, true, 0);
            relief.requestViewport(view, size, false, true, encRelief);
            relief.wait();
            if (auto update = relief.take(); update && !update->meshes.empty()) {
                std::cout << "Prepared " << update->meshes.size() << " relief tile(s)\n";
            } else {
                std::cerr << "Relief unavailable for the initial view\n";
            }
        } else {
            // Cache the padded image that a window of this size requests.
            const auto visible = rasterViewport(view, size, options.width, options.height);
            const auto [extent, width, height] = chart::padNoaaRaster(visible.bounds, visible.width, visible.height);
            if (!chart::loadNoaaRaster(extent, width, height, options.sources.cacheDirectory, options.sources.offline,
                                      options.sources.refresh)) {
                throw std::runtime_error("Official NOAA portrayal is unavailable for the initial view");
            }
            std::cout << "Prepared official NOAA ENC Viewer portrayal\n";
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse(argc, argv);
        if (options.help) {
            std::cout << usage;
            return 0;
        }
        if (options.prepareCatalogue) {
            const auto started = std::chrono::steady_clock::now();
            const auto built = chart::prepareCatalogue(options.sources.cacheDirectory, options.sources.catalogue,
                                                       options.sources.offline);
            const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - started;
            std::cout << "Portrayal catalogue prepared in " << (options.sources.cacheDirectory / "portrayal").string()
                      << " (" << built << " atlas(es) built, " << elapsed.count() << " s)\n";
            return 0;
        }
        chart::PreparationPool preparation(options.preparationJobs.value_or(chart::preparationWorkerCount()));
        if (options.rendering.profile) std::clog << "Preparation workers: " << preparation.size() << '\n';
        if (options.prepareOnly) {
            prepare(options, preparation);
        } else {
            show(options, preparation);
        }
    } catch (const std::exception& error) {
        std::cerr << "chartplotter: " << error.what() << '\n';
        return 1;
    }
}
