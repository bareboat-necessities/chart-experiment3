#include "renderer.hpp"
#include "navigation.hpp"
#include "relief_mesh.hpp"

#include "chart_frag_spv.hpp"
#include "chart_vert_spv.hpp"
#include "raster_frag_spv.hpp"
#include "raster_vert_spv.hpp"
#include "relief_frag_spv.hpp"
#include "relief_vert_spv.hpp"

#include <SDL.h>
#include <SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace chart {
namespace {

constexpr auto waitForever = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t framesInFlight = 2;
constexpr VkDeviceSize mebibyte = 1024U * 1024;
constexpr VkDeviceSize pageBytes = 2 * mebibyte;
constexpr double symbolMargin = 96.0;
constexpr double reliefBuoyGroundLimit = 4.0;
constexpr double earthRadius = worldWidth / (2.0 * std::numbers::pi);
constexpr float landExaggeration = 2.0F;
constexpr float depthExaggeration = 12.0F;
constexpr VkFormat textureFormat = VK_FORMAT_R8G8B8A8_UNORM;

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) {
        throw std::runtime_error(std::string(operation) + " failed (VkResult " +
                                 std::to_string(result) + ")");
    }
}

[[noreturn]] void sdlError(const char* operation) {
    throw std::runtime_error(std::string(operation) + " failed: " + SDL_GetError());
}

template<class T>
T vkInfo(VkStructureType type) {
    T info{};
    info.sType = type;
    return info;
}

template<class T, class Query>
std::vector<T> enumerate(Query query, const char* operation) {
    for (;;) {
        std::uint32_t count{};
        check(query(&count, static_cast<T*>(nullptr)), operation);
        if (count == 0) {
            return {};
        }
        std::vector<T> values(count);
        const VkResult result = query(&count, values.data());
        if (result != VK_INCOMPLETE) {
            check(result, operation);
            values.resize(count);
            return values;
        }
    }
}

constexpr bool srgbFormat(VkFormat format) {
    return format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB ||
           format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

constexpr bool bgraFormat(VkFormat format) {
    return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
}

constexpr bool snapshotFormat(VkFormat format) {
    return bgraFormat(format) || format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB ||
           format == VK_FORMAT_A8B8G8R8_UNORM_PACK32 || format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

float clearChannel(unsigned value, VkFormat format) {
    const auto channel = static_cast<float>(value) / 255.0F;
    if (!srgbFormat(format)) {
        return channel;
    }
    return channel <= 0.04045F ? channel / 12.92F : std::pow((channel + 0.055F) / 1.055F, 2.4F);
}

struct QueueFamilies {
    std::uint32_t graphics;
    std::uint32_t present;
};

std::optional<QueueFamilies> findQueues(VkPhysicalDevice device, VkSurfaceKHR surface) {
    std::uint32_t count{};
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    std::optional<std::uint32_t> graphics;
    std::optional<std::uint32_t> present;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (families[index].queueCount == 0) {
            continue;
        }
        VkBool32 presents{};
        check(vkGetPhysicalDeviceSurfaceSupportKHR(device, index, surface, &presents),
              "Vulkan presentation support query");
        const bool renders = (families[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        if (renders && presents) {
            return QueueFamilies{index, index};
        }
        if (renders && !graphics) {
            graphics = index;
        }
        if (presents && !present) {
            present = index;
        }
    }
    if (graphics && present) {
        return QueueFamilies{*graphics, *present};
    }
    return std::nullopt;
}

std::vector<VkSurfaceFormatKHR> surfaceFormats(VkPhysicalDevice device, VkSurfaceKHR surface) {
    return enumerate<VkSurfaceFormatKHR>([&](auto* count, VkSurfaceFormatKHR* formats) {
        return vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, count, formats);
    }, "Vulkan surface format query");
}

VkSurfaceFormatKHR selectFormat(std::span<const VkSurfaceFormatKHR> formats) {
    if (formats.empty()) {
        throw std::runtime_error("Vulkan surface has no presentation formats");
    }
    if (formats.size() == 1 && formats.front().format == VK_FORMAT_UNDEFINED) {
        return {VK_FORMAT_B8G8R8A8_UNORM, formats.front().colorSpace};
    }
    for (auto format : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB}) {
        const auto match = std::ranges::find_if(formats, [format](auto candidate) {
            return candidate.format == format && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        });
        if (match != formats.end()) {
            return *match;
        }
    }
    return formats.front();
}

struct Buffer {
    VkDevice device{};
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    std::byte* mapped{};
    VkDeviceSize capacity{};

    Buffer() = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() { reset(); }

    void reset() {
        if (!device) {
            return;
        }
        if (mapped) {
            vkUnmapMemory(device, memory);
        }
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        device = {};
        buffer = {};
        memory = {};
        mapped = nullptr;
        capacity = 0;
    }
};

enum class BufferPurpose { geometry, relief, upload, readback };

struct Texture {
    VkDevice device;
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkDescriptorPool descriptors{};
    VkDescriptorSet descriptor{};
    VkExtent2D extent{};
    Bounds bounds;
    Buffer staging;
    std::uint64_t uploadSerial{};
    std::uint64_t lastUse{};

    explicit Texture(VkDevice owner) : device(owner) {}
    Texture(const Texture&) = delete;
    Texture& operator=(const Texture&) = delete;
    ~Texture() {
        vkDestroyDescriptorPool(device, descriptors, nullptr);
        vkDestroyImageView(device, view, nullptr);
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, memory, nullptr);
    }
};

struct Shader {
    VkDevice device;
    VkShaderModule module{};

    Shader(VkDevice owner, std::span<const std::uint32_t> code) : device(owner) {
        auto info = vkInfo<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = code.size_bytes();
        info.pCode = code.data();
        check(vkCreateShaderModule(device, &info, nullptr, &module), "Vulkan shader creation");
    }
    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;
    ~Shader() { vkDestroyShaderModule(device, module, nullptr); }
};

struct Page {
    Buffer geometry;
    VkDeviceSize used{};
    std::uint64_t lastUse{};
    std::vector<const Tile*> tiles;
};

struct ResidentTile {
    Page* page{};
    std::uint32_t firstVertex{};
    std::uint32_t pageIndex{};
};

struct VisibleTile {
    const Tile* tile{};
    double shift{};
    std::uint32_t firstVertex{};
    std::uint32_t vertexCount{};
    ResidentTile geometry;
};

struct ReliefAnnotation {
    ReliefKind kind;
    const Chart* chart;
    Point anchor;
    Bounds pixels;
    std::vector<VisibleTile> ranges;
};

struct Upload {
    Page* page{};
    std::span<const Vertex> vertices;
    VkBufferCopy copy{};
};

struct Frame {
    VkCommandBuffer commands{};
    VkSemaphore imageAvailable{};
    VkFence ready{};
    Buffer staging;
    std::uint64_t serial{};
};

struct SwapImage {
    VkImage image{};
    VkImageView view{};
    VkFramebuffer framebuffer{};
    VkSemaphore presentReady{};
};

struct AttachmentImage {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkDeviceSize bytes{};
};

using Clock = std::chrono::steady_clock;
double millis(Clock::duration duration) { return std::chrono::duration<double, std::milli>(duration).count(); }

struct Profile {
    std::size_t frames{}, draws{}, gpuFrames{};
    double cpu{}, wait{}, tiles{}, record{}, present{}, gpu{}, slowest{};
    VkDeviceSize geometry{}, staging{}, multisample{};
};

// A render pass and its pipelines for one attachment configuration.
struct PipelineSet {
    VkFormat format{VK_FORMAT_UNDEFINED};
    VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
    VkFormat depth{VK_FORMAT_UNDEFINED};
    VkRenderPass renderPass{};
    VkPipeline chart{}, raster{}, relief{}, reliefLine{}, reliefFill{};
};

struct OrderedChart {
    const Chart* chart{};
    std::vector<const Tile*> tiles;
};

struct ChartTransform {
    std::array<float, 2> tileCenter;
    std::array<float, 2> worldToClip;
    std::array<float, 2> pixelToClip;
    std::array<float, 2> cameraRight;
    std::array<float, 2> cameraUp;
    float pixelsPerMeter;
    std::uint32_t oriented;
    std::uint32_t uprightOffsets;
    std::uint32_t reliefFill;
};

struct RasterTransform {
    std::array<std::array<float, 2>, 4> corners;
};

struct ReliefTransform {
    std::array<float, 2> origin;
    std::array<float, 2> right;
    std::array<float, 2> forward;
    std::array<float, 2> worldToClip;
    float cosine;
    float sine;
    float depthScale;
    float groundToMercator;
    float heightLimit;
    float landExaggeration;
    float depthExaggeration;
    float shorelineDepthBias;
};

struct ReliefGeometry {
    std::shared_ptr<const ReliefMesh> mesh;
    Buffer buffer;
    std::uint64_t lastUse{};
};

struct VisibleRelief {
    ReliefGeometry* geometry;
    double shift;
};

enum class DrawPass { chart, raster, relief, reliefLine, reliefFill };

static_assert(sizeof(ChartTransform) == 56);
static_assert(sizeof(RasterTransform) == 32);
static_assert(sizeof(ReliefTransform) == 64);
static_assert(sizeof(ReliefVertex) == 28);
static_assert(static_cast<std::uint32_t>(ReliefMaterial::inferred) == 0);
static_assert(static_cast<std::uint32_t>(ReliefMaterial::land) == 1);
static_assert(static_cast<std::uint32_t>(ReliefMaterial::water) == 2);

double dot(Point a, Point b) {
    return a.x * b.x + a.y * b.y;
}

double reliefHeight(double elevation, double groundToMercator, double limit) {
    // Match relief.vert, preserving the full exaggeration until off-screen relief needs compression.
    const auto raw = elevation * (elevation < 0.0 ? depthExaggeration : landExaggeration) * groundToMercator;
    const auto linearLimit = limit * 0.5;
    const auto excess = std::max(std::abs(raw) - linearLimit, 0.0);
    return std::copysign(std::min(std::abs(raw), linearLimit) - linearLimit * std::expm1(-excess / linearLimit), raw);
}

bool hasReliefSurface(const ReliefMesh& mesh) {
    return !mesh.vertices.empty() && !mesh.indices.empty();
}

VkDeviceSize shorelineBufferOffset(const ReliefMesh& mesh) {
    return hasReliefSurface(mesh) ? mesh.vertices.size() * sizeof(ReliefVertex) +
        mesh.indices.size() * sizeof(std::uint32_t) : 0;
}

Bounds annotationBounds(const VisibleTile& draw, View view, ViewBasis basis) {
    const Point delta{draw.tile->origin.x + draw.shift - view.center.x,
                      draw.tile->origin.y - view.center.y};
    const auto vertices = std::span{draw.tile->vertices}.subspan(draw.firstVertex, draw.vertexCount);
    Bounds bounds;
    for (const auto& vertex : vertices) {
        double scale = 1.0;
        if (vertex.offsetScale != 0.0F) {
            const double worldScale = std::abs(vertex.offsetScale) / view.metersPerPixel;
            scale = vertex.offsetScale < 0.0F ? std::min(worldScale, 1.0) : worldScale;
        }
        const Point position{delta.x + vertex.x, delta.y + vertex.y};
        bounds.include({dot(position, basis.horizontal) / view.metersPerPixel + vertex.offsetX * scale,
                        dot(position, basis.vertical) / view.metersPerPixel + vertex.offsetY * scale});
    }
    return bounds;
}

} // namespace

class Renderer::Impl {
public:
    Impl(SDL_Window* window, RendererOptions options) : window_(window), options_(options) {}
    ~Impl();

    void initialize();
    void addChart(const Chart& chart);
    void removeChart(const Chart& chart);
    void setRelief(std::vector<std::shared_ptr<const ReliefMesh>> meshes);
    void setRaster(const Raster& raster);
    void clearRaster();
    void requestSnapshot() {
        snapshot_.reset();
        snapshotRequested_ = true;
    }
    [[nodiscard]] std::optional<Raster> takeSnapshot() { return std::exchange(snapshot_, std::nullopt); }
    bool draw(View view);
    void resize() { swapchainDirty_ = true; }
    [[nodiscard]] std::string deviceName() const { return deviceProperties_.deviceName; }

private:
    void createInstance();
    void selectDevice();
    void createDevice();
    void createFrames();
    void createTextureResources();
    [[nodiscard]] VkSampleCountFlagBits sampleCount(VkFormat format, VkExtent2D extent) const;
    [[nodiscard]] VkFormat depthFormat(VkSampleCountFlagBits samples, VkExtent2D extent) const;
    void createPipeline(VkFormat format);
    void destroyPipelines(PipelineSet& set) const;
    void createDrawPipeline(VkFormat format, DrawPass pass, VkPipeline& output) const;
    bool createAttachment(AttachmentImage& attachment, VkFormat format, VkImageUsageFlags usage,
                          VkImageAspectFlags aspect);
    void destroyAttachment(AttachmentImage& attachment);
    void destroyImages();
    bool recreateSwapchain(int width, int height);
    void createImages();
    void createFramebuffers();
    void destroyFramebuffers();
    void chooseAttachments();
    void rebuildAttachments();
    void createBuffer(Buffer& buffer, VkDeviceSize capacity, BufferPurpose purpose) const;
    [[nodiscard]] std::unique_ptr<Texture> createTexture(VkExtent2D extent,
                                                        std::span<const std::uint8_t> rgba) const;
    [[nodiscard]] std::optional<std::uint32_t> memoryType(std::uint32_t allowed,
                                                          VkMemoryPropertyFlags flags) const;
    void selectTiles(View view, int width, int height);
    void prepareGeometry();
    ResidentTile uploadTile(const Tile& tile);
    Page* recyclePage(VkDeviceSize size);
    void releaseUnusedPages();
    void recordUploads(Frame& frame);
    void releaseCompletedTextures();
    void uploadTexture(VkCommandBuffer commands, Texture& texture) const;
    void uploadRaster(VkCommandBuffer commands);
    void prepareRelief(View view, int width, int height);
    std::size_t recordRelief(VkCommandBuffer commands, View view, ViewBasis basis, int width, int height,
                             std::span<const VisibleTile> fills) const;
    void recordRaster(VkCommandBuffer commands, View view, ViewBasis basis, int width, int height) const;
    std::size_t recordNative(VkCommandBuffer commands, View view, ViewBasis basis, int width, int height,
                             std::span<const VisibleTile> draws, bool uprightOffsets = false,
                             bool reliefFill = false) const;
    std::size_t recordChart(VkCommandBuffer commands, std::uint32_t image, View view,
                            int width, int height) const;
    void readGpuTime(std::size_t frame);
    void printProfile(double idleTime);
    void recordPresentation(VkCommandBuffer commands, VkImage image, bool capture) const;
    void completeSnapshot(const Frame& frame, View view, int width, int height);

    SDL_Window* window_;
    RendererOptions options_;
    Profile profile_;
    VkQueryPool timestamps_{};
    std::uint32_t timestampBits_{};
    std::vector<OrderedChart> charts_;
    VkInstance instance_{};
    VkSurfaceKHR surface_{};
    VkPhysicalDevice physical_{};
    VkPhysicalDeviceProperties deviceProperties_{};
    VkPhysicalDeviceMemoryProperties memoryProperties_{};
    QueueFamilies queues_{};
    VkDevice device_{};
    VkQueue graphicsQueue_{};
    VkQueue presentQueue_{};
    VkCommandPool commandPool_{};
    std::array<Frame, framesInFlight> frames_;
    std::size_t frameIndex_{};
    VkSwapchainKHR swapchain_{};
    VkExtent2D extent_{};
    VkFormat format_{VK_FORMAT_UNDEFINED};
    VkSampleCountFlagBits samples_{VK_SAMPLE_COUNT_1_BIT};
    bool snapshotSupported_{};
    bool snapshotRequested_{};
    Buffer snapshotBuffer_;
    std::optional<Raster> snapshot_;
    VkPipelineLayout pipelineLayout_{};
    VkRenderPass renderPass_{};
    VkPipeline pipeline_{};
    VkSampler textureSampler_{};
    VkDescriptorSetLayout textureDescriptors_{};
    VkPipelineLayout rasterLayout_{};
    VkPipeline rasterPipeline_{};
    VkPipelineLayout reliefLayout_{};
    VkPipeline reliefPipeline_{};
    VkPipeline reliefLinePipeline_{};
    VkPipeline reliefFillPipeline_{};
    VkFormat depthFormat_{VK_FORMAT_UNDEFINED};
    bool reliefEnabled_{};
    std::vector<std::unique_ptr<ReliefGeometry>> reliefGeometry_;
    std::vector<std::unique_ptr<ReliefGeometry>> retiredRelief_;
    std::vector<VisibleRelief> visibleRelief_;
    double depthHalfSpan_{};
    double reliefGroundScale_{};
    double reliefHeightLimit_{};
    std::unique_ptr<Texture> symbolTexture_;
    bool symbolAtlasLoaded_{};
    std::uint32_t background_{color(218, 226, 226)};
    std::unique_ptr<Texture> pendingRaster_;
    std::unique_ptr<Texture> activeRaster_;
    std::vector<std::unique_ptr<Texture>> retiredTextures_;
    std::vector<SwapImage> images_;
    AttachmentImage multisampleColor_;
    AttachmentImage depth_;
    bool swapchainDirty_{true};
    bool attachmentsDirty_{};
    bool mailboxReported_{};
    // Attachment configuration of the active pipelines, and inactive sets kept for reuse.
    VkFormat pipelineFormat_{VK_FORMAT_UNDEFINED};
    VkSampleCountFlagBits pipelineSamples_{VK_SAMPLE_COUNT_1_BIT};
    VkFormat pipelineDepth_{VK_FORMAT_UNDEFINED};
    std::vector<PipelineSet> pipelineSets_;
    std::vector<VisibleTile> visible_;
    std::size_t reliefAreaCount_{};
    std::optional<View> selectedView_;
    int selectedWidth_{}, selectedHeight_{};
    std::vector<std::unique_ptr<Page>> pages_;
    std::unordered_map<const Tile*, ResidentTile> resident_;
    std::vector<Upload> uploads_;
    VkDeviceSize cachedBytes_{};
    VkDeviceSize uploadBytes_{};
    std::uint64_t serial_{};
    std::uint64_t completedSerial_{};
};

Renderer::Impl::~Impl() {
    if (device_) {
        const auto start = Clock::now();
        vkDeviceWaitIdle(device_);
        if (options_.profile) printProfile(millis(Clock::now() - start));
        vkDestroyQueryPool(device_, timestamps_, nullptr);
        destroyImages();
        PipelineSet active{{}, {}, {}, renderPass_, pipeline_, rasterPipeline_, reliefPipeline_,
                           reliefLinePipeline_, reliefFillPipeline_};
        destroyPipelines(active);
        for (auto& set : pipelineSets_) destroyPipelines(set);
        vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
        vkDestroyPipelineLayout(device_, rasterLayout_, nullptr);
        vkDestroyPipelineLayout(device_, reliefLayout_, nullptr);
        symbolTexture_.reset();
        pendingRaster_.reset();
        activeRaster_.reset();
        retiredTextures_.clear();
        vkDestroyDescriptorSetLayout(device_, textureDescriptors_, nullptr);
        vkDestroySampler(device_, textureSampler_, nullptr);
        pages_.clear();
        reliefGeometry_.clear();
        retiredRelief_.clear();
        snapshotBuffer_.reset();
        for (auto& frame : frames_) {
            frame.staging.reset();
            vkDestroyFence(device_, frame.ready, nullptr);
            vkDestroySemaphore(device_, frame.imageAvailable, nullptr);
        }
        vkDestroyCommandPool(device_, commandPool_, nullptr);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        vkDestroyInstance(instance_, nullptr);
    }
}

void Renderer::Impl::initialize() {
    createInstance();
    selectDevice();
    createDevice();
    if (options_.profile) {
        std::uint32_t count{};
        vkGetPhysicalDeviceQueueFamilyProperties(physical_, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical_, &count, families.data());
        timestampBits_ = families[queues_.graphics].timestampValidBits;
        if (timestampBits_) {
            auto queries = vkInfo<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
            queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
            queries.queryCount = 2 * framesInFlight;
            check(vkCreateQueryPool(device_, &queries, nullptr, &timestamps_), "Vulkan profiling query pool creation");
        }
    }
    createFrames();
    createTextureResources();
}

void Renderer::Impl::addChart(const Chart& chart) {
    selectedView_.reset();
    if (chart.atlas && !symbolAtlasLoaded_) {
        auto texture = createTexture({chart.atlas->width, chart.atlas->height}, chart.atlas->rgba);
        retiredTextures_.push_back(std::move(symbolTexture_));
        symbolTexture_ = std::move(texture);
        symbolAtlasLoaded_ = true;
        background_ = chart.atlas->background;
    }
    OrderedChart ordered{&chart, {}};
    ordered.tiles.reserve(chart.tiles.size());
    for (const auto& tile : chart.tiles) {
        if (!tile.vertices.empty() && tile.bounds.valid()) {
            ordered.tiles.push_back(&tile);
        }
    }
    std::ranges::stable_sort(ordered.tiles, {}, &Tile::order);
    const auto byScale = [](const OrderedChart& left, const OrderedChart& right) {
        if (left.chart->usageBand != right.chart->usageBand) {
            return left.chart->usageBand < right.chart->usageBand;
        }
        if (left.chart->compilationScale != right.chart->compilationScale) {
            return left.chart->compilationScale > right.chart->compilationScale;
        }
        // Charts arrive as they finish preparing; keep the draw order stable.
        return left.chart->name < right.chart->name;
    };
    charts_.insert(std::ranges::upper_bound(charts_, ordered, byScale), std::move(ordered));
}

void Renderer::Impl::removeChart(const Chart& chart) {
    if (std::erase_if(charts_, [&](const OrderedChart& entry) { return entry.chart == &chart; }) == 0) {
        return;
    }

    // The last draw has already copied any upload spans into a staging buffer.
    // Keep GPU pages alive until their submission serial completes.
    visible_.clear();
    selectedView_.reset();
    uploads_.clear();
    uploadBytes_ = 0;
    for (const auto& tile : chart.tiles) {
        const auto entry = resident_.find(&tile);
        if (entry == resident_.end()) {
            continue;
        }
        const auto index = entry->second.pageIndex;
        auto& pageTiles = entry->second.page->tiles;
        const auto* last = pageTiles.back();
        pageTiles[index] = last;
        resident_.at(last).pageIndex = index;
        pageTiles.pop_back();
        resident_.erase(entry);
    }
}

void Renderer::Impl::createInstance() {
    unsigned count{};
    if (SDL_Vulkan_GetInstanceExtensions(window_, &count, nullptr) != SDL_TRUE) {
        sdlError("SDL Vulkan extension query");
    }
    std::vector<const char*> extensions(count);
    if (SDL_Vulkan_GetInstanceExtensions(window_, &count, extensions.data()) != SDL_TRUE) {
        sdlError("SDL Vulkan extension query");
    }
    auto application = vkInfo<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    application.pApplicationName = "NOAA ENC Chartplotter";
    application.apiVersion = VK_API_VERSION_1_0;
    auto configuration = vkInfo<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    configuration.pApplicationInfo = &application;
    configuration.enabledExtensionCount = count;
    configuration.ppEnabledExtensionNames = extensions.data();
    check(vkCreateInstance(&configuration, nullptr, &instance_), "Vulkan instance creation");
    if (SDL_Vulkan_CreateSurface(window_, instance_, &surface_) != SDL_TRUE) {
        sdlError("SDL Vulkan surface creation");
    }
}

void Renderer::Impl::selectDevice() {
    const auto devices = enumerate<VkPhysicalDevice>([&](auto* count, auto* values) {
        return vkEnumeratePhysicalDevices(instance_, count, values);
    }, "Vulkan physical device query");
    int bestScore = -1;
    for (const auto candidate : devices) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(candidate, &properties);
        int score{};
        switch (properties.deviceType) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            score = 4;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            score = 3;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            score = 2;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:
            score = 0;
            break;
        default:
            score = 1;
            break;
        }
        if (score <= bestScore) {
            continue;
        }
        const auto extensions = enumerate<VkExtensionProperties>([&](auto* count, auto* values) {
            return vkEnumerateDeviceExtensionProperties(candidate, nullptr, count, values);
        }, "Vulkan device extension query");
        const auto hasSwapchain = std::ranges::any_of(extensions, [](const auto& extension) {
            return std::string_view(extension.extensionName) == VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        });
        if (!hasSwapchain) {
            continue;
        }
        const auto families = findQueues(candidate, surface_);
        if (families && !surfaceFormats(candidate, surface_).empty()) {
            bestScore = score;
            physical_ = candidate;
            deviceProperties_ = properties;
            queues_ = *families;
        }
    }
    if (!physical_) {
        throw std::runtime_error("No Vulkan device can render to this window");
    }
    vkGetPhysicalDeviceMemoryProperties(physical_, &memoryProperties_);
}

void Renderer::Impl::createDevice() {
    const float priority = 1.0F;
    const std::array indices{queues_.graphics, queues_.present};
    const std::uint32_t count = queues_.graphics == queues_.present ? 1 : 2;
    std::array<VkDeviceQueueCreateInfo, 2> queueInfo{};
    for (std::uint32_t index = 0; index < count; ++index) {
        auto& info = queueInfo[index];
        info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        info.queueFamilyIndex = indices[index];
        info.queueCount = 1;
        info.pQueuePriorities = &priority;
    }
    constexpr const char* extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    auto configuration = vkInfo<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    configuration.queueCreateInfoCount = count;
    configuration.pQueueCreateInfos = queueInfo.data();
    configuration.enabledExtensionCount = 1;
    configuration.ppEnabledExtensionNames = &extension;
    check(vkCreateDevice(physical_, &configuration, nullptr, &device_), "Vulkan device creation");
    vkGetDeviceQueue(device_, queues_.graphics, 0, &graphicsQueue_);
    vkGetDeviceQueue(device_, queues_.present, 0, &presentQueue_);
}

void Renderer::Impl::createFrames() {
    auto pool = vkInfo<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = queues_.graphics;
    check(vkCreateCommandPool(device_, &pool, nullptr, &commandPool_), "Vulkan command pool creation");
    auto allocation = vkInfo<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    allocation.commandPool = commandPool_;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = static_cast<std::uint32_t>(frames_.size());
    std::array<VkCommandBuffer, framesInFlight> commands{};
    check(vkAllocateCommandBuffers(device_, &allocation, commands.data()), "Vulkan command allocation");
    auto fence = vkInfo<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    const auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    for (std::size_t index = 0; index < frames_.size(); ++index) {
        auto& frame = frames_[index];
        frame.commands = commands[index];
        check(vkCreateFence(device_, &fence, nullptr, &frame.ready), "Vulkan frame fence creation");
        check(vkCreateSemaphore(device_, &semaphore, nullptr, &frame.imageAvailable),
              "Vulkan image-available semaphore creation");
    }
}

void Renderer::Impl::createTextureResources() {
    auto sampler = vkInfo<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    sampler.magFilter = VK_FILTER_LINEAR;
    sampler.minFilter = VK_FILTER_LINEAR;
    sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(device_, &sampler, nullptr, &textureSampler_), "Vulkan chart texture sampler creation");

    const VkDescriptorSetLayoutBinding textureBinding{
        0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    auto descriptors = vkInfo<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    descriptors.bindingCount = 1;
    descriptors.pBindings = &textureBinding;
    check(vkCreateDescriptorSetLayout(device_, &descriptors, nullptr, &textureDescriptors_),
          "Vulkan chart texture descriptor layout creation");

    VkPushConstantRange pushConstants{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(ChartTransform)};
    auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &textureDescriptors_;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &pushConstants;
    check(vkCreatePipelineLayout(device_, &layout, nullptr, &pipelineLayout_), "Vulkan chart pipeline layout creation");
    pushConstants.size = sizeof(RasterTransform);
    check(vkCreatePipelineLayout(device_, &layout, nullptr, &rasterLayout_),
          "Vulkan raster pipeline layout creation");
    pushConstants.size = sizeof(ReliefTransform);
    layout.setLayoutCount = 0;
    layout.pSetLayouts = nullptr;
    check(vkCreatePipelineLayout(device_, &layout, nullptr, &reliefLayout_),
          "Vulkan relief pipeline layout creation");

    constexpr std::array<std::uint8_t, 4> white{255, 255, 255, 255};
    symbolTexture_ = createTexture({1, 1}, white);
}

VkSampleCountFlagBits Renderer::Impl::sampleCount(VkFormat format, VkExtent2D extent) const {
    const unsigned limit = options_.samples ? options_.samples : reliefEnabled_ ? 1U : 4U;
    if (limit == 1) return VK_SAMPLE_COUNT_1_BIT;
    VkImageFormatProperties properties{};
    const auto result = vkGetPhysicalDeviceImageFormatProperties(
        physical_, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT, 0, &properties);
    if (result != VK_SUCCESS || extent.width > properties.maxExtent.width ||
        extent.height > properties.maxExtent.height) {
        return VK_SAMPLE_COUNT_1_BIT;
    }
    const auto supported = properties.sampleCounts & deviceProperties_.limits.framebufferColorSampleCounts;
    for (const auto count : {VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT}) {
        if (static_cast<unsigned>(count) <= limit && (supported & count)) {
            return count;
        }
    }
    return VK_SAMPLE_COUNT_1_BIT;
}

VkFormat Renderer::Impl::depthFormat(VkSampleCountFlagBits samples, VkExtent2D extent) const {
    if (!(deviceProperties_.limits.framebufferDepthSampleCounts & samples)) return VK_FORMAT_UNDEFINED;
    for (const auto format : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
        VkImageFormatProperties properties{};
        if (vkGetPhysicalDeviceImageFormatProperties(
                physical_, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT,
                0, &properties) == VK_SUCCESS && (properties.sampleCounts & samples) &&
            extent.width <= properties.maxExtent.width && extent.height <= properties.maxExtent.height) {
            return format;
        }
    }
    return VK_FORMAT_UNDEFINED;
}

void Renderer::Impl::destroyPipelines(PipelineSet& set) const {
    for (auto pipeline : {set.chart, set.raster, set.relief, set.reliefLine, set.reliefFill}) {
        vkDestroyPipeline(device_, pipeline, nullptr);
    }
    vkDestroyRenderPass(device_, set.renderPass, nullptr);
    set = {};
}

void Renderer::Impl::createPipeline(VkFormat format) {
    // Callers have waited for the device. Keep the outgoing set: tilting back
    // and forth across the relief threshold alternates between two sets.
    if (renderPass_) {
        pipelineSets_.push_back({pipelineFormat_, pipelineSamples_, pipelineDepth_, renderPass_, pipeline_,
                                 rasterPipeline_, reliefPipeline_, reliefLinePipeline_, reliefFillPipeline_});
    }
    pipeline_ = {};
    rasterPipeline_ = {};
    reliefPipeline_ = {};
    reliefLinePipeline_ = {};
    reliefFillPipeline_ = {};
    renderPass_ = {};
    pipelineFormat_ = format;
    pipelineSamples_ = samples_;
    pipelineDepth_ = depthFormat_;
    const auto cached = std::ranges::find_if(pipelineSets_, [&](const PipelineSet& set) {
        return set.format == format && set.samples == samples_ && set.depth == depthFormat_;
    });
    if (cached != pipelineSets_.end()) {
        renderPass_ = cached->renderPass;
        pipeline_ = cached->chart;
        rasterPipeline_ = cached->raster;
        reliefPipeline_ = cached->relief;
        reliefLinePipeline_ = cached->reliefLine;
        reliefFillPipeline_ = cached->reliefFill;
        pipelineSets_.erase(cached);
        if ((pendingRaster_ || activeRaster_) && !rasterPipeline_) {
            createDrawPipeline(format, DrawPass::raster, rasterPipeline_);
        }
        return;
    }
    // A surface format change leaves sets for the old format unusable.
    std::erase_if(pipelineSets_, [&](PipelineSet& set) {
        if (set.format == format) return false;
        destroyPipelines(set);
        return true;
    });

    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = format;
    colorAttachment.samples = samples_;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    auto resolveAttachment = colorAttachment;
    resolveAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    resolveAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    const bool multisampled = samples_ != VK_SAMPLE_COUNT_1_BIT;
    if (multisampled) {
        // Present and read back the resolved image. The multisample color
        // attachment is transient and never needs to be stored on its own.
        colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    const bool hasDepth = depthFormat_ != VK_FORMAT_UNDEFINED;
    auto depthAttachment = colorAttachment;
    depthAttachment.format = depthFormat_;
    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depthAttachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    const std::array attachments{colorAttachment, multisampled ? resolveAttachment : depthAttachment, depthAttachment};
    const VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference resolveReference{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference depthReference{multisampled ? 2U : 1U, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;
    subpass.pResolveAttachments = multisampled ? &resolveReference : nullptr;
    subpass.pDepthStencilAttachment = hasDepth ? &depthReference : nullptr;
    // Each transient attachment is shared by successive frames on this queue.
    // Serialize its previous reads and writes before clearing it again.
    VkSubpassDependency dependency{
        VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        multisampled ? VkAccessFlags{VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT} : 0U,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, 0};
    if (hasDepth) {
        constexpr auto depthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        constexpr auto depthAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependency.srcStageMask |= depthStages;
        dependency.dstStageMask |= depthStages;
        dependency.srcAccessMask |= depthAccess;
        dependency.dstAccessMask |= depthAccess;
    }
    auto renderPass = vkInfo<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    renderPass.attachmentCount = 1U + multisampled + hasDepth;
    renderPass.pAttachments = attachments.data();
    renderPass.subpassCount = 1;
    renderPass.pSubpasses = &subpass;
    renderPass.dependencyCount = 1;
    renderPass.pDependencies = &dependency;
    check(vkCreateRenderPass(device_, &renderPass, nullptr, &renderPass_), "Vulkan chart render pass creation");
    createDrawPipeline(format, DrawPass::chart, pipeline_);
    if (pendingRaster_ || activeRaster_) {
        createDrawPipeline(format, DrawPass::raster, rasterPipeline_);
    }
    if (hasDepth) {
        createDrawPipeline(format, DrawPass::relief, reliefPipeline_);
        createDrawPipeline(format, DrawPass::reliefLine, reliefLinePipeline_);
        createDrawPipeline(format, DrawPass::reliefFill, reliefFillPipeline_);
    }
}

void Renderer::Impl::createDrawPipeline(VkFormat format, DrawPass pass, VkPipeline& output) const {
    using Words = std::span<const std::uint32_t>;
    const bool rasterOverlay = pass == DrawPass::raster;
    const bool reliefLine = pass == DrawPass::reliefLine;
    const bool reliefFill = pass == DrawPass::reliefFill;
    const bool relief = pass == DrawPass::relief || reliefLine;
    const Shader vertex(device_, relief ? Words(relief_vert_spv)
                                        : rasterOverlay ? Words(raster_vert_spv) : Words(chart_vert_spv));
    const Shader fragment(device_, relief ? Words(relief_frag_spv)
                                          : rasterOverlay ? Words(raster_frag_spv) : Words(chart_frag_spv));
    const VkBool32 srgbTarget = srgbFormat(format);
    const VkSpecializationMapEntry map{0, 0, sizeof(srgbTarget)};
    const VkSpecializationInfo specialization{1, &map, sizeof(srgbTarget), &srgbTarget};
    const std::array<VkBool32, 2> fillConstants{srgbTarget, VK_TRUE};
    const std::array fillMap{map, VkSpecializationMapEntry{1, sizeof(VkBool32), sizeof(VkBool32)}};
    const VkSpecializationInfo fillSpecialization{2, fillMap.data(), sizeof(fillConstants), fillConstants.data()};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex.module;
    stages[0].pName = "main";
    stages[0].pSpecializationInfo = rasterOverlay || relief ? nullptr : &specialization;
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment.module;
    stages[1].pName = "main";
    stages[1].pSpecializationInfo = reliefFill ? &fillSpecialization : &specialization;

    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputBindingDescription reliefBinding{0, sizeof(ReliefVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::array<VkVertexInputAttributeDescription, 5> attributes{{
        {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, offsetX)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, rgba)},
        {3, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, u)},
        {4, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, offsetScale)},
    }};
    const std::array<VkVertexInputAttributeDescription, 3> reliefAttributes{{
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(ReliefVertex, x)},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(ReliefVertex, nx)},
        {2, 0, VK_FORMAT_R32_UINT, offsetof(ReliefVertex, material)},
    }};
    auto vertexInput = vkInfo<VkPipelineVertexInputStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    if (!rasterOverlay) {
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = relief ? &reliefBinding : &binding;
        vertexInput.vertexAttributeDescriptionCount = relief ? reliefAttributes.size() : attributes.size();
        vertexInput.pVertexAttributeDescriptions = relief ? reliefAttributes.data() : attributes.data();
    }
    auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = rasterOverlay ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
        : reliefLine ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto viewport = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    auto raster = vkInfo<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0F;
    auto multisample = vkInfo<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisample.rasterizationSamples = samples_;
    auto depth = vkInfo<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    depth.depthTestEnable = relief || reliefFill;
    depth.depthWriteEnable = relief && !reliefLine;
    depth.depthCompareOp = reliefFill ? VK_COMPARE_OP_EQUAL :
                          reliefLine ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_LESS;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = pass != DrawPass::relief;
    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    auto blend = vkInfo<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const std::array states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto dynamic = vkInfo<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(states.size());
    dynamic.pDynamicStates = states.data();
    auto pipeline = vkInfo<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    pipeline.stageCount = static_cast<std::uint32_t>(stages.size());
    pipeline.pStages = stages.data();
    pipeline.pVertexInputState = &vertexInput;
    pipeline.pInputAssemblyState = &assembly;
    pipeline.pViewportState = &viewport;
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &multisample;
    pipeline.pDepthStencilState = depthFormat_ != VK_FORMAT_UNDEFINED ? &depth : nullptr;
    pipeline.pColorBlendState = &blend;
    pipeline.pDynamicState = &dynamic;
    pipeline.layout = relief ? reliefLayout_ : rasterOverlay ? rasterLayout_ : pipelineLayout_;
    pipeline.renderPass = renderPass_;
    check(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &pipeline, nullptr, &output),
          "Vulkan chart pipeline creation");
}

void Renderer::Impl::destroyFramebuffers() {
    for (auto& image : images_) {
        vkDestroyFramebuffer(device_, image.framebuffer, nullptr);
        image.framebuffer = {};
    }
    destroyAttachment(multisampleColor_);
    destroyAttachment(depth_);
}

void Renderer::Impl::destroyImages() {
    destroyFramebuffers();
    for (auto& image : images_) {
        vkDestroySemaphore(device_, image.presentReady, nullptr);
        vkDestroyImageView(device_, image.view, nullptr);
    }
    images_.clear();
    vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = {};
}

bool Renderer::Impl::recreateSwapchain(int width, int height) {
    VkSurfaceCapabilitiesKHR capabilities{};
    check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &capabilities),
          "Vulkan surface capabilities query");
    auto extent = capabilities.currentExtent;
    if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
        extent.width = std::clamp(static_cast<std::uint32_t>(width), capabilities.minImageExtent.width,
                                  capabilities.maxImageExtent.width);
        extent.height = std::clamp(static_cast<std::uint32_t>(height), capabilities.minImageExtent.height,
                                   capabilities.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
        return false;
    }
    if (swapchain_) {
        check(vkDeviceWaitIdle(device_), "Vulkan swapchain retirement");
        completedSerial_ = serial_;
        destroyFramebuffers();
        destroyImages();
    }
    const auto surfaceFormat = selectFormat(surfaceFormats(physical_, surface_));
    auto info = vkInfo<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
    info.surface = surface_;
    info.minImageCount = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount != 0) {
        info.minImageCount = std::min(info.minImageCount, capabilities.maxImageCount);
    }
    info.imageFormat = surfaceFormat.format;
    info.imageColorSpace = surfaceFormat.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    snapshotSupported_ = (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
                         surfaceFormat.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                         snapshotFormat(surfaceFormat.format);
    if (snapshotSupported_) {
        info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    const std::array queueIndices{queues_.graphics, queues_.present};
    if (queueIndices[0] != queueIndices[1]) {
        info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = static_cast<std::uint32_t>(queueIndices.size());
        info.pQueueFamilyIndices = queueIndices.data();
    }
    info.preTransform = capabilities.currentTransform;
    for (auto alpha : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                       VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR}) {
        if (capabilities.supportedCompositeAlpha & alpha) {
            info.compositeAlpha = alpha;
            break;
        }
    }
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (options_.mailbox) {
        const auto modes = enumerate<VkPresentModeKHR>([&](auto* count, auto* values) {
            return vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, count, values);
        }, "Vulkan present mode query");
        if (std::ranges::find(modes, VK_PRESENT_MODE_MAILBOX_KHR) != modes.end()) {
            info.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        } else if (!mailboxReported_) {
            std::clog << "Vulkan mailbox presentation unavailable; using FIFO\n";
            mailboxReported_ = true;
        }
    }
    info.clipped = VK_TRUE;
    const auto result = vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return false;
    }
    check(result, "Vulkan swapchain creation");
    format_ = surfaceFormat.format;
    extent_ = extent;
    chooseAttachments();
    createImages();
    createFramebuffers();
    swapchainDirty_ = false;
    attachmentsDirty_ = false;
    return true;
}

void Renderer::Impl::chooseAttachments() {
    auto samples = sampleCount(format_, extent_);
    auto depth = reliefEnabled_ ? depthFormat(samples, extent_) : VK_FORMAT_UNDEFINED;
    if (reliefEnabled_ && depth == VK_FORMAT_UNDEFINED) {
        depth = depthFormat(VK_SAMPLE_COUNT_1_BIT, extent_);
        if (depth != VK_FORMAT_UNDEFINED) samples = VK_SAMPLE_COUNT_1_BIT;
    }
    if (!renderPass_ || pipelineFormat_ != format_ || samples != samples_ || depth != depthFormat_) {
        samples_ = samples;
        depthFormat_ = depth;
        createPipeline(format_);
    }
}

void Renderer::Impl::rebuildAttachments() {
    // Entering or leaving relief changes multisampling and depth. The
    // swapchain images and their views stay; only attachments, framebuffers
    // and the active pipelines change.
    check(vkDeviceWaitIdle(device_), "Vulkan attachment retirement");
    completedSerial_ = serial_;
    destroyFramebuffers();
    chooseAttachments();
    createFramebuffers();
    attachmentsDirty_ = false;
}

bool Renderer::Impl::createAttachment(AttachmentImage& attachment, VkFormat format, VkImageUsageFlags usage,
                                      VkImageAspectFlags aspect) {
    const auto available = [](VkResult result, const char* operation) {
        if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) {
            return false;
        }
        check(result, operation);
        return true;
    };
    auto image = vkInfo<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {extent_.width, extent_.height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = samples_;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = usage | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!available(vkCreateImage(device_, &image, nullptr, &attachment.image),
                   "Vulkan transient chart image creation")) {
        return false;
    }

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, attachment.image, &requirements);
    auto type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                                        VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    if (!type) {
        type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (!type) {
        return false;
    }
    auto allocation = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = *type;
    if (!available(vkAllocateMemory(device_, &allocation, nullptr, &attachment.memory),
                   "Vulkan transient chart allocation")) {
        return false;
    }
    attachment.bytes = requirements.size;
    if (!available(vkBindImageMemory(device_, attachment.image, attachment.memory, 0),
                   "Vulkan transient chart memory binding")) {
        return false;
    }

    auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    view.image = attachment.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {aspect, 0, 1, 0, 1};
    return available(vkCreateImageView(device_, &view, nullptr, &attachment.view),
                     "Vulkan transient chart image view creation");
}

void Renderer::Impl::destroyAttachment(AttachmentImage& attachment) {
    vkDestroyImageView(device_, attachment.view, nullptr);
    vkDestroyImage(device_, attachment.image, nullptr);
    vkFreeMemory(device_, attachment.memory, nullptr);
    attachment = {};
}

void Renderer::Impl::createImages() {
    const auto handles = enumerate<VkImage>([&](auto* count, auto* values) {
        return vkGetSwapchainImagesKHR(device_, swapchain_, count, values);
    }, "Vulkan swapchain image query");
    images_.resize(handles.size());
    for (std::size_t index = 0; index < handles.size(); ++index) {
        auto& entry = images_[index];
        entry.image = handles[index];
        auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        view.image = entry.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format_;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device_, &view, nullptr, &entry.view), "Vulkan chart image view creation");
        const auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        // Reacquiring this image also retires the presentation queue's wait on its semaphore.
        check(vkCreateSemaphore(device_, &semaphore, nullptr, &entry.presentReady),
              "Vulkan present-ready semaphore creation");
    }
}

void Renderer::Impl::createFramebuffers() {
    if (samples_ != VK_SAMPLE_COUNT_1_BIT &&
        !createAttachment(multisampleColor_, format_, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
        destroyAttachment(multisampleColor_);
        samples_ = VK_SAMPLE_COUNT_1_BIT;
        if (depthFormat_ != VK_FORMAT_UNDEFINED) depthFormat_ = depthFormat(samples_, extent_);
        createPipeline(format_);
    }
    if (depthFormat_ != VK_FORMAT_UNDEFINED &&
        !createAttachment(depth_, depthFormat_, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                          VK_IMAGE_ASPECT_DEPTH_BIT)) {
        destroyAttachment(depth_);
        depthFormat_ = VK_FORMAT_UNDEFINED;
        createPipeline(format_);
        std::clog << "Vulkan relief depth attachment unavailable\n";
    }
    for (auto& entry : images_) {
        const bool multisampled = samples_ != VK_SAMPLE_COUNT_1_BIT;
        const bool hasDepth = depthFormat_ != VK_FORMAT_UNDEFINED;
        const std::array attachments{multisampled ? multisampleColor_.view : entry.view,
                                     multisampled ? entry.view : depth_.view, depth_.view};
        auto framebuffer = vkInfo<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        framebuffer.renderPass = renderPass_;
        framebuffer.attachmentCount = 1U + multisampled + hasDepth;
        framebuffer.pAttachments = attachments.data();
        framebuffer.width = extent_.width;
        framebuffer.height = extent_.height;
        framebuffer.layers = 1;
        check(vkCreateFramebuffer(device_, &framebuffer, nullptr, &entry.framebuffer),
              "Vulkan framebuffer creation");
    }
}

std::optional<std::uint32_t> Renderer::Impl::memoryType(std::uint32_t allowed,
                                                       VkMemoryPropertyFlags flags) const {
    for (std::uint32_t type = 0; type < memoryProperties_.memoryTypeCount; ++type) {
        if ((allowed & (1U << type)) && (memoryProperties_.memoryTypes[type].propertyFlags & flags) == flags) {
            return type;
        }
    }
    return std::nullopt;
}

void Renderer::Impl::createBuffer(Buffer& buffer, VkDeviceSize capacity, BufferPurpose purpose) const {
    buffer.reset();
    buffer.device = device_;
    auto info = vkInfo<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.size = capacity;
    switch (purpose) {
    case BufferPurpose::geometry:
        info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        break;
    case BufferPurpose::relief:
        info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        break;
    case BufferPurpose::upload:
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        break;
    case BufferPurpose::readback:
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        break;
    }
    check(vkCreateBuffer(device_, &info, nullptr, &buffer.buffer), "Vulkan chart buffer creation");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, buffer.buffer, &requirements);
    constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    std::optional<std::uint32_t> type;
    if (purpose == BufferPurpose::readback) {
        type = memoryType(requirements.memoryTypeBits, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (!type) {
            type = memoryType(requirements.memoryTypeBits, host);
        }
    } else if (purpose == BufferPurpose::relief) {
        type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | host);
        if (!type) type = memoryType(requirements.memoryTypeBits, host);
    } else if (purpose == BufferPurpose::upload) {
        type = memoryType(requirements.memoryTypeBits, host);
    } else {
        // Pi and other unified-memory GPUs can fill the final buffer without a transfer.
        if (deviceProperties_.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | host);
        }
        if (!type) {
            type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        }
    }
    if (!type) {
        throw std::runtime_error("No usable memory type for a Vulkan chart buffer");
    }
    auto allocate = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = *type;
    check(vkAllocateMemory(device_, &allocate, nullptr, &buffer.memory), "Vulkan chart buffer memory allocation");
    check(vkBindBufferMemory(device_, buffer.buffer, buffer.memory, 0), "Vulkan chart buffer memory binding");
    const auto flags = memoryProperties_.memoryTypes[*type].propertyFlags;
    if ((flags & host) == host) {
        void* mapped{};
        check(vkMapMemory(device_, buffer.memory, 0, capacity, 0, &mapped), "Vulkan chart memory mapping");
        buffer.mapped = static_cast<std::byte*>(mapped);
    }
    buffer.capacity = capacity;
}

std::unique_ptr<Texture> Renderer::Impl::createTexture(VkExtent2D extent,
                                                       std::span<const std::uint8_t> rgba) const {
    const auto limit = deviceProperties_.limits.maxImageDimension2D;
    if (extent.width == 0 || extent.height == 0 || extent.width > limit || extent.height > limit ||
        static_cast<std::size_t>(extent.width) > std::numeric_limits<std::size_t>::max() / 4 / extent.height ||
        rgba.size() != static_cast<std::size_t>(extent.width) * extent.height * 4) {
        throw std::invalid_argument("Invalid Vulkan chart texture dimensions or pixels");
    }
    auto texture = std::make_unique<Texture>(device_);
    texture->extent = extent;

    auto image = vkInfo<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = textureFormat;
    image.extent = {extent.width, extent.height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    check(vkCreateImage(device_, &image, nullptr, &texture->image), "Vulkan chart texture creation");

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, texture->image, &requirements);
    const auto type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!type) {
        throw std::runtime_error("No usable memory type for a Vulkan chart texture");
    }
    auto allocate = vkInfo<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = *type;
    check(vkAllocateMemory(device_, &allocate, nullptr, &texture->memory), "Vulkan chart texture memory allocation");
    check(vkBindImageMemory(device_, texture->image, texture->memory, 0), "Vulkan chart texture memory binding");

    auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    view.image = texture->image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = textureFormat;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(vkCreateImageView(device_, &view, nullptr, &texture->view), "Vulkan chart texture view creation");

    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    auto pool = vkInfo<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    pool.maxSets = 1;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &poolSize;
    check(vkCreateDescriptorPool(device_, &pool, nullptr, &texture->descriptors),
          "Vulkan chart texture descriptor pool creation");
    auto set = vkInfo<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    set.descriptorPool = texture->descriptors;
    set.descriptorSetCount = 1;
    set.pSetLayouts = &textureDescriptors_;
    check(vkAllocateDescriptorSets(device_, &set, &texture->descriptor), "Vulkan chart texture descriptor allocation");
    const VkDescriptorImageInfo descriptor{textureSampler_, texture->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    auto write = vkInfo<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = texture->descriptor;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &descriptor;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);

    createBuffer(texture->staging, rgba.size(), BufferPurpose::upload);
    std::memcpy(texture->staging.mapped, rgba.data(), rgba.size());
    return texture;
}

void Renderer::Impl::setRaster(const Raster& raster) {
    if (!raster.bounds.valid() || raster.bounds.west == raster.bounds.east ||
        raster.bounds.south == raster.bounds.north) {
        throw std::invalid_argument("Invalid NOAA raster bounds");
    }
    auto texture = createTexture({raster.width, raster.height}, raster.rgba);
    texture->bounds = raster.bounds;
    if (renderPass_ && !rasterPipeline_) {
        createDrawPipeline(format_, DrawPass::raster, rasterPipeline_);
    }
    pendingRaster_ = std::move(texture);
}

void Renderer::Impl::clearRaster() {
    pendingRaster_.reset();
    if (activeRaster_) {
        retiredTextures_.push_back(std::move(activeRaster_));
    }
    releaseCompletedTextures();
}

void Renderer::Impl::setRelief(std::vector<std::shared_ptr<const ReliefMesh>> meshes) {
    std::vector<std::unique_ptr<ReliefGeometry>> next;
    next.reserve(meshes.size());
    for (auto& mesh : meshes) {
        if (!mesh || !mesh->bounds.valid() || (!hasReliefSurface(*mesh) && mesh->shorelines.empty())) continue;
        const auto existing = std::ranges::find_if(reliefGeometry_, [&](const auto& geometry) {
            return geometry && geometry->mesh == mesh;
        });
        if (existing != reliefGeometry_.end()) {
            next.push_back(std::move(*existing));
        } else {
            auto geometry = std::make_unique<ReliefGeometry>();
            geometry->mesh = std::move(mesh);
            next.push_back(std::move(geometry));
        }
    }
    for (auto& geometry : reliefGeometry_) {
        if (geometry && geometry->lastUse > completedSerial_) retiredRelief_.push_back(std::move(geometry));
    }
    reliefGeometry_ = std::move(next);
}

void Renderer::Impl::prepareRelief(View view, int width, int height) {
    std::erase_if(retiredRelief_, [this](const auto& geometry) { return geometry->lastUse <= completedSerial_; });
    visibleRelief_.clear();
    if (!usesRelief(view) || !reliefPipeline_) return;

    const auto radians = view.tilt * std::numbers::pi / 180.0;
    const double sine = std::sin(radians), cosine = std::cos(radians);
    const auto basis = viewBasis(view);
    const Point forward{-basis.horizontal.y, basis.horizontal.x};
    const double halfWidth = width * view.metersPerPixel * 0.5;
    const double halfHeight = height * view.metersPerPixel * 0.5;
    reliefGroundScale_ = std::cosh(view.center.y / earthRadius);
    reliefHeightLimit_ = std::max(1.0, 0.7 * halfHeight / sine);
    depthHalfSpan_ = 1.0;
    for (auto& item : reliefGeometry_) {
        const auto& mesh = *item->mesh;
        const auto center = mesh.bounds.center();
        const auto minimumHeight = reliefHeight(mesh.minimumElevation, reliefGroundScale_, reliefHeightLimit_);
        const auto maximumHeight = reliefHeight(mesh.maximumElevation, reliefGroundScale_, reliefHeightLimit_);
        const Point half{(mesh.bounds.east - mesh.bounds.west) * 0.5,
                         (mesh.bounds.north - mesh.bounds.south) * 0.5};
        const auto halfAlong = [half](Point axis) { return std::abs(axis.x) * half.x + std::abs(axis.y) * half.y; };
        const double halfForward = halfAlong(forward);
        const double nearest = std::round((view.center.x - center.x) / worldWidth);
        for (int copy = -1; copy <= 1; ++copy) {
            const auto shift = (nearest + copy) * worldWidth;
            const Point delta{center.x + shift - view.center.x, center.y - view.center.y};
            const auto forwardCenter = dot(delta, forward);
            if (std::abs(dot(delta, basis.horizontal)) > halfWidth + halfAlong(basis.horizontal) ||
                (forwardCenter - halfForward) * cosine + minimumHeight * sine > halfHeight ||
                (forwardCenter + halfForward) * cosine + maximumHeight * sine < -halfHeight) continue;

            if (!item->buffer.buffer) {
                const auto offset = shorelineBufferOffset(mesh);
                const auto shorelines = mesh.shorelines.size() * sizeof(ReliefVertex);
                createBuffer(item->buffer, offset + shorelines, BufferPurpose::relief);
                if (offset) {
                    const auto vertices = mesh.vertices.size() * sizeof(ReliefVertex);
                    std::memcpy(item->buffer.mapped, mesh.vertices.data(), vertices);
                    std::memcpy(item->buffer.mapped + vertices, mesh.indices.data(), offset - vertices);
                }
                if (shorelines) {
                    std::memcpy(item->buffer.mapped + offset, mesh.shorelines.data(), shorelines);
                }
            }
            const double near = (forwardCenter - halfForward) * sine - maximumHeight * cosine;
            const double far = (forwardCenter + halfForward) * sine - minimumHeight * cosine;
            depthHalfSpan_ = std::max({depthHalfSpan_, std::abs(near), std::abs(far)});
            item->lastUse = serial_;
            visibleRelief_.push_back({item.get(), shift});
        }
    }
}

std::size_t Renderer::Impl::recordRelief(VkCommandBuffer commands, View view, ViewBasis basis,
                                        int width, int height, std::span<const VisibleTile> fills) const {
    if (visibleRelief_.empty()) return recordNative(commands, view, basis, width, height, fills, false, true);
    const auto radians = view.tilt * std::numbers::pi / 180.0;
    const auto right = static_cast<float>(basis.horizontal.x);
    const auto forward = static_cast<float>(basis.horizontal.y);
    ReliefTransform transform{
        {}, {right, forward}, {-forward, right},
        {static_cast<float>(2.0 / (width * view.metersPerPixel)),
         static_cast<float>(-2.0 / (height * view.metersPerPixel))},
        static_cast<float>(std::cos(radians)), static_cast<float>(std::sin(radians)),
        static_cast<float>(0.49 / depthHalfSpan_), static_cast<float>(reliefGroundScale_),
        static_cast<float>(reliefHeightLimit_), landExaggeration, depthExaggeration, 0};
    // A one-pixel line can be sampled slightly above or below its center. Convert
    // a pixel's vertical span at sea level to depth to keep coplanar lines visible.
    const auto shorelineDepthBias = 0.00004F + transform.depthScale *
        static_cast<float>(view.metersPerPixel * std::tan(radians));
    const auto pushTransform = [&](VisibleRelief draw, bool shoreline) {
        const auto& mesh = *draw.geometry->mesh;
        transform.origin = {static_cast<float>(mesh.origin.x + draw.shift - view.center.x),
                            static_cast<float>(mesh.origin.y - view.center.y)};
        transform.shorelineDepthBias = shoreline ? shorelineDepthBias : 0.0F;
        vkCmdPushConstants(commands, reliefLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);
    };
    constexpr VkDeviceSize bufferOffset{};
    std::size_t terrainDraws{};
    for (auto draw : visibleRelief_) {
        const auto& geometry = *draw.geometry;
        const auto& mesh = *geometry.mesh;
        if (!hasReliefSurface(mesh)) continue;
        if (terrainDraws == 0) vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, reliefPipeline_);
        pushTransform(draw, false);
        vkCmdBindVertexBuffers(commands, 0, 1, &geometry.buffer.buffer, &bufferOffset);
        vkCmdBindIndexBuffer(commands, geometry.buffer.buffer, mesh.vertices.size() * sizeof(ReliefVertex),
                             VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(commands, static_cast<std::uint32_t>(mesh.indices.size()), 1, 0, 0, 0);
        ++terrainDraws;
    }

    // A fill at the cleared depth can shade only samples left uncovered by
    // terrain. Draw it before the translucent charted shoreline.
    const auto fillDraws = recordNative(commands, view, basis, width, height, fills, false, true);

    // Give all terrain tiles a chance to occlude the charted shoreline before drawing it.
    std::size_t shorelineDraws{};
    for (auto draw : visibleRelief_) {
        const auto& geometry = *draw.geometry;
        const auto& mesh = *geometry.mesh;
        if (mesh.shorelines.empty()) continue;
        if (shorelineDraws == 0) vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, reliefLinePipeline_);
        pushTransform(draw, true);
        const auto offset = shorelineBufferOffset(mesh);
        vkCmdBindVertexBuffers(commands, 0, 1, &geometry.buffer.buffer, &offset);
        vkCmdDraw(commands, static_cast<std::uint32_t>(mesh.shorelines.size()), 1, 0, 0);
        ++shorelineDraws;
    }
    return terrainDraws + fillDraws + shorelineDraws;
}

void Renderer::Impl::selectTiles(View view, int width, int height) {
    if (selectedView_ && selectedWidth_ == width && selectedHeight_ == height &&
        selectedView_->center.x == view.center.x && selectedView_->center.y == view.center.y &&
        selectedView_->metersPerPixel == view.metersPerPixel && selectedView_->rotation == view.rotation &&
        selectedView_->tilt == view.tilt) return;
    selectedView_ = view;
    selectedWidth_ = width;
    selectedHeight_ = height;
    visible_.clear();
    reliefAreaCount_ = 0;
    const Bounds footprint = viewportBounds(view, {static_cast<double>(width), static_cast<double>(height)},
                                             symbolMargin);
    const double halfX = (width * 0.5 + symbolMargin) * view.metersPerPixel;
    const double halfY = (height * 0.5 + symbolMargin) * view.metersPerPixel;
    const bool oriented = view.rotation != 0.0 || view.tilt != 0.0;
    const bool steep = usesRelief(view);
    const bool buoysVisible = steep &&
        view.metersPerPixel / std::cosh(view.center.y / earthRadius) <= reliefBuoyGroundLimit;
    const auto basis = viewBasis(view);
    std::vector<ReliefAnnotation> annotations;
    std::map<std::tuple<ReliefKind, std::size_t, double, double>, std::size_t> byAnchor;
    for (std::size_t chartIndex = 0; chartIndex < charts_.size(); ++chartIndex) {
        const auto& ordered = charts_[chartIndex];
        const auto& chart = *ordered.chart;
        if (!chart.bounds.valid()) {
            continue;
        }
        const double nearest = std::round((view.center.x - chart.bounds.center().x) / worldWidth);
        for (int copy = -1; copy <= 1; ++copy) {
            const double shift = (nearest + copy) * worldWidth;
            const Bounds visibleBounds{footprint.west - shift, footprint.south,
                                       footprint.east - shift, footprint.north};
            const auto intersects = [&](Bounds bounds) {
                if (!bounds.intersects(visibleBounds)) return false;
                if (!oriented) return true;
                const auto center = bounds.center();
                const Point delta{center.x + shift - view.center.x, center.y - view.center.y};
                const Point half{(bounds.east - bounds.west) * 0.5, (bounds.north - bounds.south) * 0.5};
                // Once the world-axis bounds overlap, test the camera axes too.
                const auto within = [&](Point axis, double span) {
                    return std::abs(dot(delta, axis)) <= span + std::abs(axis.x) * half.x +
                                                        std::abs(axis.y) * half.y;
                };
                return within(basis.horizontal, halfX) && within(basis.vertical, halfY);
            };
            if (!intersects(chart.bounds)) {
                continue;
            }
            for (const auto* tile : ordered.tiles) {
                if (!intersects(tile->bounds) ||
                    (tile->maxMetersPerPixel != 0 && view.metersPerPixel > tile->maxMetersPerPixel)) continue;
                if (!steep) {
                    visible_.push_back({tile, shift, 0, static_cast<std::uint32_t>(tile->vertices.size()), {}});
                    continue;
                }
                for (const auto& range : tile->reliefRanges) {
                    if (range.kind == ReliefKind::buoy && !buoysVisible) continue;
                    const VisibleTile draw{tile, shift, range.firstVertex, range.vertexCount, {}};
                    if (range.kind == ReliefKind::area) {
                        visible_.push_back(draw);
                        continue;
                    }
                    const auto& vertex = tile->vertices[range.firstVertex];
                    const Point anchor{tile->origin.x + shift + vertex.x, tile->origin.y + vertex.y};
                    const auto [entry, inserted] = byAnchor.try_emplace(
                        std::tuple{range.kind, chartIndex, anchor.x, anchor.y}, annotations.size());
                    if (inserted) {
                        annotations.push_back({range.kind, &chart, anchor, {}, {}});
                    }
                    auto& annotation = annotations[entry->second];
                    annotation.pixels.merge(annotationBounds(draw, view, basis));
                    annotation.ranges.push_back(draw);
                }
            }
        }
    }
    if (!steep) return;

    reliefAreaCount_ = visible_.size();
    const Bounds screen{-width * 0.5, -height * 0.5, width * 0.5, height * 0.5};
    std::erase_if(annotations, [&](const auto& annotation) { return !annotation.pixels.intersects(screen); });
    // Give place names first choice of space. Within a group, favor the center
    // of the view, then more detailed charts for features at the same position.
    std::ranges::sort(annotations, {}, [](const ReliefAnnotation& annotation) {
        const auto center = annotation.pixels.center();
        const auto band = annotation.chart->usageBand;
        const auto scale = annotation.chart->compilationScale;
        return std::tuple{annotation.kind != ReliefKind::geographicLabel, dot(center, center),
                          std::numeric_limits<std::uint32_t>::max() - band,
                          scale != 0 ? scale : std::numeric_limits<std::uint32_t>::max(),
                          std::string_view(annotation.chart->name), annotation.anchor.x, annotation.anchor.y};
    });
    std::vector<Bounds> occupied;
    for (const auto& annotation : annotations) {
        const double gap = annotation.kind == ReliefKind::geographicLabel ? 8.0 : 3.0;
        const auto& pixels = annotation.pixels;
        const Bounds box{pixels.west - gap, pixels.south - gap, pixels.east + gap, pixels.north + gap};
        if (std::ranges::any_of(occupied, [&](Bounds earlier) { return box.intersects(earlier); })) continue;
        occupied.push_back(box);
        visible_.insert(visible_.end(), annotation.ranges.begin(), annotation.ranges.end());
    }
}

void Renderer::Impl::prepareGeometry() {
    uploads_.clear();
    uploadBytes_ = 0;
    // Mark existing pages first so trimming cannot remove one needed later this frame.
    for (auto& draw : visible_) {
        draw.geometry = {};
        const auto entry = resident_.find(draw.tile);
        if (entry != resident_.end()) {
            draw.geometry = entry->second;
            draw.geometry.page->lastUse = serial_;
        }
    }
    releaseUnusedPages();
    for (auto& draw : visible_) {
        if (!draw.geometry.page) {
            const auto existing = resident_.find(draw.tile);
            draw.geometry = existing == resident_.end() ? uploadTile(*draw.tile) : existing->second;
        }
    }
    releaseUnusedPages();
}

ResidentTile Renderer::Impl::uploadTile(const Tile& tile) {
    if (tile.vertices.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("Cached chart tile exceeds Vulkan's draw count limit");
    }
    const VkDeviceSize size = tile.vertices.size() * sizeof(Vertex);
    Page* page = pages_.empty() ? nullptr : pages_.back().get();
    if (!page || page->geometry.capacity - page->used < size ||
        (page->used + size) / sizeof(Vertex) > std::numeric_limits<std::uint32_t>::max()) {
        page = recyclePage(size);
    }
    if (!page) {
        auto next = std::make_unique<Page>();
        createBuffer(next->geometry, std::max(pageBytes, size), BufferPurpose::geometry);
        cachedBytes_ += next->geometry.capacity;
        page = pages_.emplace_back(std::move(next)).get();
    }
    if (page->geometry.mapped) {
        std::memcpy(page->geometry.mapped + page->used, tile.vertices.data(), size);
    } else {
        uploads_.push_back({page, tile.vertices, {uploadBytes_, page->used, size}});
        uploadBytes_ += size;
    }
    const ResidentTile geometry{page, static_cast<std::uint32_t>(page->used / sizeof(Vertex)),
                                static_cast<std::uint32_t>(page->tiles.size())};
    page->used += size;
    page->lastUse = serial_;
    page->tiles.push_back(&tile);
    resident_.emplace(&tile, geometry);
    return geometry;
}

Page* Renderer::Impl::recyclePage(VkDeviceSize size) {
    // At the cache budget, refill the least recently drawn page that the GPU
    // has finished with, instead of freeing one page and allocating another.
    if (cachedBytes_ + std::max(pageBytes, size) <= options_.cacheMiB * mebibyte) {
        return nullptr;
    }
    const auto oldest = std::ranges::min_element(pages_, {}, [&](const auto& page) {
        return page->lastUse <= completedSerial_ && page->geometry.capacity >= size
            ? page->lastUse : std::numeric_limits<std::uint64_t>::max();
    });
    if (oldest == pages_.end() || (*oldest)->lastUse > completedSerial_ || (*oldest)->geometry.capacity < size) {
        return nullptr;
    }
    for (const Tile* tile : (*oldest)->tiles) {
        resident_.erase(tile);
    }
    (*oldest)->tiles.clear();
    (*oldest)->used = 0;
    // New tiles append to the last page.
    std::rotate(oldest, std::next(oldest), pages_.end());
    return pages_.back().get();
}

void Renderer::Impl::releaseUnusedPages() {
    // Graphics fence signal operations also cover earlier submissions to that queue.
    std::erase_if(pages_, [this](const auto& page) {
        if (page->tiles.empty() && page->lastUse <= completedSerial_) {
            cachedBytes_ -= page->geometry.capacity;
            return true;
        }
        return false;
    });
    // The current viewport can exceed the budget, in which case visible pages are kept.
    while (cachedBytes_ > options_.cacheMiB * mebibyte) {
        const auto oldest = std::ranges::min_element(pages_, {}, [](const auto& page) { return page->lastUse; });
        if (oldest == pages_.end() || (*oldest)->lastUse > completedSerial_) {
            break;
        }
        for (const Tile* tile : (*oldest)->tiles) {
            resident_.erase(tile);
        }
        cachedBytes_ -= (*oldest)->geometry.capacity;
        pages_.erase(oldest);
    }
}

void Renderer::Impl::recordUploads(Frame& frame) {
    if (uploads_.empty()) {
        return;
    }
    if (frame.staging.capacity < uploadBytes_) {
        const VkDeviceSize capacity = ((uploadBytes_ - 1) / pageBytes + 1) * pageBytes;
        createBuffer(frame.staging, capacity, BufferPurpose::upload);
    }
    Page* activePage{};
    VkBufferCopy activeCopy{};
    const auto copyToPage = [&] {
        if (activePage) {
            vkCmdCopyBuffer(frame.commands, frame.staging.buffer, activePage->geometry.buffer, 1, &activeCopy);
        }
    };
    for (const auto& upload : uploads_) {
        std::memcpy(frame.staging.mapped + upload.copy.srcOffset, upload.vertices.data(), upload.copy.size);
        if (activePage == upload.page) {
            activeCopy.size += upload.copy.size;
        } else {
            copyToPage();
            activePage = upload.page;
            activeCopy = upload.copy;
        }
    }
    copyToPage();
    auto barrier = vkInfo<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
    vkCmdPipelineBarrier(frame.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                         0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void Renderer::Impl::releaseCompletedTextures() {
    std::erase_if(retiredTextures_, [this](const auto& texture) { return texture->lastUse <= completedSerial_; });
    for (auto* texture : {symbolTexture_.get(), activeRaster_.get()}) {
        if (texture && texture->uploadSerial != 0 && texture->uploadSerial <= completedSerial_) {
            texture->staging.reset();
        }
    }
}

void Renderer::Impl::uploadTexture(VkCommandBuffer commands, Texture& texture) const {
    auto barrier = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = texture.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {texture.extent.width, texture.extent.height, 1};
    vkCmdCopyBufferToImage(commands, texture.staging.buffer, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);

    texture.uploadSerial = serial_;
}

void Renderer::Impl::uploadRaster(VkCommandBuffer commands) {
    if (!pendingRaster_) {
        return;
    }
    uploadTexture(commands, *pendingRaster_);
    if (activeRaster_) {
        retiredTextures_.push_back(std::move(activeRaster_));
    }
    activeRaster_ = std::move(pendingRaster_);
}

void Renderer::Impl::recordRaster(VkCommandBuffer commands, View view, ViewBasis basis, int width, int height) const {
    if (!activeRaster_) {
        return;
    }
    const auto& bounds = activeRaster_->bounds;
    const auto footprint = viewportBounds(view, {static_cast<double>(width), static_cast<double>(height)});
    const double scaleX = 2.0 / (width * view.metersPerPixel);
    const double scaleY = -2.0 / (height * view.metersPerPixel);
    const double nearest = std::round((view.center.x - bounds.center().x) / worldWidth);
    bool bound = false;
    for (int copy = -1; copy <= 1; ++copy) {
        const double shift = (nearest + copy) * worldWidth;
        if (!Bounds{bounds.west + shift, bounds.south, bounds.east + shift, bounds.north}.intersects(footprint)) {
            continue;
        }
        if (!bound) {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, rasterPipeline_);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, rasterLayout_,
                                    0, 1, &activeRaster_->descriptor, 0, nullptr);
            bound = true;
        }
        const auto corner = [&](double x, double y) {
            const Point delta{x + (shift - view.center.x), y - view.center.y};
            return std::array{static_cast<float>(dot(delta, basis.horizontal) * scaleX),
                              static_cast<float>(dot(delta, basis.vertical) * scaleY)};
        };
        const RasterTransform transform{{corner(bounds.west, bounds.north), corner(bounds.east, bounds.north),
                                         corner(bounds.west, bounds.south), corner(bounds.east, bounds.south)}};
        vkCmdPushConstants(commands, rasterLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);
        vkCmdDraw(commands, 4, 1, 0, 0);
    }
}

std::size_t Renderer::Impl::recordChart(VkCommandBuffer commands, std::uint32_t image, View view,
                                        int width, int height) const {
    const bool multisampled = samples_ != VK_SAMPLE_COUNT_1_BIT;
    const bool hasDepth = depthFormat_ != VK_FORMAT_UNDEFINED;
    std::array<VkClearValue, 3> clear{};
    clear[0].color = {{clearChannel(background_ & 0xffU, format_),
                       clearChannel((background_ >> 8) & 0xffU, format_),
                       clearChannel((background_ >> 16) & 0xffU, format_), 1.0F}};
    if (hasDepth) clear[multisampled ? 2 : 1].depthStencil = {1.0F, 0};
    auto render = vkInfo<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    render.renderPass = renderPass_;
    render.framebuffer = images_[image].framebuffer;
    render.renderArea = {{0, 0}, extent_};
    render.clearValueCount = hasDepth ? 2U + multisampled : 1U;
    render.pClearValues = clear.data();
    vkCmdBeginRenderPass(commands, &render, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport{0, 0, static_cast<float>(extent_.width), static_cast<float>(extent_.height), 0, 1};
    vkCmdSetViewport(commands, 0, 1, &viewport);
    vkCmdSetScissor(commands, 0, 1, &render.renderArea);

    const auto basis = viewBasis(view);
    const auto native = std::span<const VisibleTile>{visible_};
    std::size_t draws{};
    if (usesRelief(view)) {
        draws += recordRelief(commands, view, basis, width, height, native.first(reliefAreaCount_));
        draws += recordNative(commands, view, basis, width, height, native.subspan(reliefAreaCount_), true);
    } else {
        draws = recordNative(commands, view, basis, width, height, native);
        recordRaster(commands, view, basis, width, height);
    }
    vkCmdEndRenderPass(commands);
    return draws;
}

std::size_t Renderer::Impl::recordNative(VkCommandBuffer commands, View view, ViewBasis basis, int width, int height,
                                        std::span<const VisibleTile> draws, bool uprightOffsets, bool reliefFill) const {
    if (draws.empty()) return 0;
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                      reliefFill && reliefFillPipeline_ ? reliefFillPipeline_ : pipeline_);
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_,
                            0, 1, &symbolTexture_->descriptor, 0, nullptr);
    const double scaleX = 2.0 / (width * view.metersPerPixel);
    const double scaleY = -2.0 / (height * view.metersPerPixel);
    const auto oriented = view.rotation != 0.0 || view.tilt != 0.0 ? 1U : 0U;
    const VkDeviceSize bufferOffset{};
    const Page* boundPage{};
    std::size_t drawCount{};
    for (std::size_t index = 0; index < draws.size();) {
        const auto& draw = draws[index++];
        const auto firstVertex = draw.geometry.firstVertex + draw.firstVertex;
        auto count = draw.vertexCount;
        // Contiguous tiles with identical transforms can share a draw without changing paint order.
        while (index < draws.size()) {
            const auto& next = draws[index];
            if (next.geometry.page != draw.geometry.page || next.shift != draw.shift ||
                next.tile->origin.x != draw.tile->origin.x || next.tile->origin.y != draw.tile->origin.y ||
                next.geometry.firstVertex + next.firstVertex != firstVertex + count) {
                break;
            }
            count += next.vertexCount;
            ++index;
        }
        if (boundPage != draw.geometry.page) {
            boundPage = draw.geometry.page;
            vkCmdBindVertexBuffers(commands, 0, 1, &boundPage->geometry.buffer, &bufferOffset);
        }
        const Point delta{draw.tile->origin.x + draw.shift - view.center.x,
                          draw.tile->origin.y - view.center.y};
        const ChartTransform transform{{
            static_cast<float>(dot(delta, basis.horizontal) * scaleX),
            static_cast<float>(dot(delta, basis.vertical) * scaleY)},
            {static_cast<float>(scaleX), static_cast<float>(scaleY)},
            {2.0F / static_cast<float>(width), -2.0F / static_cast<float>(height)},
            {static_cast<float>(basis.horizontal.x), static_cast<float>(basis.horizontal.y)},
            {static_cast<float>(basis.vertical.x), static_cast<float>(basis.vertical.y)},
            static_cast<float>(1.0 / view.metersPerPixel), oriented, uprightOffsets ? 1U : 0U, reliefFill ? 1U : 0U};
        vkCmdPushConstants(commands, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);
        vkCmdDraw(commands, count, 1, firstVertex, 0);
        ++drawCount;
    }
    return drawCount;
}

void Renderer::Impl::recordPresentation(VkCommandBuffer commands, VkImage image, bool capture) const {
    auto layout = vkInfo<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    layout.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    layout.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    layout.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    layout.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    layout.image = image;
    layout.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    VkPipelineStageFlags sourceStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkPipelineStageFlags releaseStages = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    auto host = vkInfo<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
    if (capture) {
        layout.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        layout.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(commands, sourceStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &layout);

        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {extent_.width, extent_.height, 1};
        vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               snapshotBuffer_.buffer, 1, &copy);

        sourceStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        releaseStages |= VK_PIPELINE_STAGE_HOST_BIT;
        layout.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        layout.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = snapshotBuffer_.buffer;
        host.size = VK_WHOLE_SIZE;
    }

    layout.dstAccessMask = 0;
    layout.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(commands, sourceStage, releaseStages, 0,
                         0, nullptr, capture ? 1 : 0, capture ? &host : nullptr, 1, &layout);
}

void Renderer::Impl::completeSnapshot(const Frame& frame, View view, int width, int height) {
    check(vkWaitForFences(device_, 1, &frame.ready, VK_TRUE, waitForever), "Vulkan snapshot fence wait");
    Raster snapshot{
        viewportBounds(view, {static_cast<double>(width), static_cast<double>(height)}),
        extent_.width, extent_.height, {}};
    snapshot.rgba.resize(static_cast<std::size_t>(extent_.width) * extent_.height * 4);
    std::memcpy(snapshot.rgba.data(), snapshotBuffer_.mapped, snapshot.rgba.size());
    if (bgraFormat(format_)) {
        for (std::size_t index = 0; index < snapshot.rgba.size(); index += 4) {
            std::swap(snapshot.rgba[index], snapshot.rgba[index + 2]);
        }
    }
    snapshot_ = std::move(snapshot);
    snapshotRequested_ = false;
}

void Renderer::Impl::readGpuTime(std::size_t index) {
    auto& frame = frames_[index];
    if (!timestamps_ || !frame.serial) return;
    std::array<std::uint64_t, 2> values{};
    if (vkGetQueryPoolResults(device_, timestamps_, static_cast<std::uint32_t>(2 * index), 2,
                              sizeof(values), values.data(), sizeof(values[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        const auto mask = std::numeric_limits<std::uint64_t>::max() >> (64 - timestampBits_);
        profile_.gpu += ((values[1] - values[0]) & mask) * deviceProperties_.limits.timestampPeriod / 1.0e6;
        ++profile_.gpuFrames;
    }
}

void Renderer::Impl::printProfile(double idleTime) {
    for (std::size_t i = 0; i < frames_.size(); ++i) readGpuTime(i);
    const auto& p = profile_;
    const double frames = std::max<std::size_t>(1, p.frames);
    std::clog << "Profile: frames=" << p.frames << " avg_draws=" << p.draws / frames
              << " cpu_ms=" << p.cpu / frames << " cpu_max_ms=" << p.slowest << " wait_ms=" << p.wait / frames
              << " tile_ms=" << p.tiles / frames << " record_ms=" << p.record / frames
              << " present_ms=" << p.present / frames;
    if (p.gpuFrames) std::clog << " gpu_render_ms=" << p.gpu / p.gpuFrames;
    std::clog << " geometry_peak_mib=" << static_cast<double>(p.geometry) / mebibyte
              << " staging_peak_mib=" << static_cast<double>(p.staging) / mebibyte
              << " msaa_peak_mib=" << static_cast<double>(p.multisample) / mebibyte
              << " device_idle_on_close_ms=" << idleTime << '\n';
}

bool Renderer::Impl::draw(View view) {
    const auto start = Clock::now();
    if (!std::isfinite(view.center.x) || !std::isfinite(view.center.y) ||
        !std::isfinite(view.metersPerPixel) || view.metersPerPixel <= 0 ||
        !std::isfinite(view.rotation) || !std::isfinite(view.tilt)) {
        throw std::invalid_argument("Invalid chart view");
    }
    int width{}, height{};
    SDL_GetWindowSize(window_, &width, &height);
    int drawableWidth{}, drawableHeight{};
    SDL_Vulkan_GetDrawableSize(window_, &drawableWidth, &drawableHeight);
    if (width <= 0 || height <= 0 || drawableWidth <= 0 || drawableHeight <= 0 ||
        (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED)) {
        return false;
    }
    const bool needRelief = usesRelief(view);
    if (needRelief != reliefEnabled_ && (needRelief || options_.samples == 0)) {
        reliefEnabled_ = needRelief;
        attachmentsDirty_ = true;
    } else if (swapchainDirty_) {
        reliefEnabled_ = needRelief;
    }
    if (swapchainDirty_) {
        if (!recreateSwapchain(drawableWidth, drawableHeight)) return false;
    } else if (attachmentsDirty_) {
        rebuildAttachments();
    }
    const bool capture = snapshotRequested_;
    if (capture) {
        if (!snapshotSupported_) {
            throw std::runtime_error("Vulkan surface does not support 8-bit sRGB framebuffer snapshots");
        }
        const auto rowBytes = static_cast<VkDeviceSize>(extent_.width) * 4;
        if (extent_.height > std::numeric_limits<std::size_t>::max() / rowBytes) {
            throw std::runtime_error("Vulkan snapshot is too large to read");
        }
        const auto size = rowBytes * extent_.height;
        if (snapshotBuffer_.capacity < size) {
            createBuffer(snapshotBuffer_, size, BufferPurpose::readback);
        }
    }
    auto& frame = frames_[frameIndex_];
    check(vkWaitForFences(device_, 1, &frame.ready, VK_TRUE, waitForever), "Vulkan frame fence wait");
    if (options_.profile) readGpuTime(frameIndex_);
    completedSerial_ = std::max(completedSerial_, frame.serial);
    releaseCompletedTextures();
    std::uint32_t index{};
    const auto acquired = vkAcquireNextImageKHR(device_, swapchain_, waitForever, frame.imageAvailable,
                                                VK_NULL_HANDLE, &index);
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
        resize();
        return false;
    }
    if (acquired != VK_SUBOPTIMAL_KHR) {
        check(acquired, "Vulkan swapchain image acquisition");
    }
    ++serial_;
    const auto acquiredAt = Clock::now();
    selectTiles(view, width, height);
    prepareGeometry();
    prepareRelief(view, width, height);
    const auto geometryAt = Clock::now();
    check(vkResetCommandBuffer(frame.commands, 0), "Vulkan command buffer reset");
    auto begin = vkInfo<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(frame.commands, &begin), "Vulkan frame command buffer begin");
    recordUploads(frame);
    if (symbolTexture_->uploadSerial == 0) {
        uploadTexture(frame.commands, *symbolTexture_);
    }
    symbolTexture_->lastUse = serial_;
    uploadRaster(frame.commands);
    if (activeRaster_) {
        activeRaster_->lastUse = serial_;
    }
    const auto& image = images_[index];
    const auto firstQuery = static_cast<std::uint32_t>(2 * frameIndex_);
    if (timestamps_) {
        vkCmdResetQueryPool(frame.commands, timestamps_, firstQuery, 2);
        vkCmdWriteTimestamp(frame.commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timestamps_, firstQuery);
    }
    const auto draws = recordChart(frame.commands, index, view, width, height);
    if (timestamps_) {
        vkCmdWriteTimestamp(frame.commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps_, firstQuery + 1);
    }
    recordPresentation(frame.commands, image.image, capture);
    check(vkEndCommandBuffer(frame.commands), "Vulkan frame command buffer end");
    check(vkResetFences(device_, 1, &frame.ready), "Vulkan frame fence reset");
    constexpr VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    auto submit = vkInfo<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &frame.imageAvailable;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &frame.commands;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &image.presentReady;
    check(vkQueueSubmit(graphicsQueue_, 1, &submit, frame.ready), "Vulkan chart submission");
    frame.serial = serial_;
    frameIndex_ = (frameIndex_ + 1) % frames_.size();
    const auto submittedAt = Clock::now();

    auto present = vkInfo<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &image.presentReady;
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain_;
    present.pImageIndices = &index;
    const auto result = vkQueuePresentKHR(presentQueue_, &present);
    const auto presentedAt = Clock::now();
    if (options_.profile) {
        ++profile_.frames;
        profile_.draws += draws;
        profile_.wait += millis(acquiredAt - start);
        profile_.tiles += millis(geometryAt - acquiredAt);
        profile_.record += millis(submittedAt - geometryAt);
        profile_.present += millis(presentedAt - submittedAt);
        profile_.cpu += millis(presentedAt - start);
        profile_.slowest = std::max(profile_.slowest, millis(presentedAt - start));
        profile_.geometry = std::max(profile_.geometry, cachedBytes_);
        profile_.staging = std::max(profile_.staging, frames_[0].staging.capacity + frames_[1].staging.capacity);
        profile_.multisample = std::max(profile_.multisample, multisampleColor_.bytes);
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        resize();
        return false;
    }
    if (result == VK_SUBOPTIMAL_KHR || acquired == VK_SUBOPTIMAL_KHR) {
        resize();
    }
    if (result != VK_SUBOPTIMAL_KHR) {
        check(result, "Vulkan chart presentation");
    }
    if (capture) {
        completeSnapshot(frame, view, width, height);
    }
    return true;
}

Renderer::Renderer(SDL_Window* window, RendererOptions options) : impl_(std::make_unique<Impl>(window, options)) {
    impl_->initialize();
}

Renderer::~Renderer() = default;

void Renderer::addChart(const Chart& chart) { impl_->addChart(chart); }

void Renderer::removeChart(const Chart& chart) { impl_->removeChart(chart); }

void Renderer::setRelief(std::vector<std::shared_ptr<const ReliefMesh>> meshes) {
    impl_->setRelief(std::move(meshes));
}

void Renderer::setRaster(const Raster& raster) { impl_->setRaster(raster); }

void Renderer::clearRaster() { impl_->clearRaster(); }

void Renderer::requestSnapshot() { impl_->requestSnapshot(); }

std::optional<Raster> Renderer::takeSnapshot() { return impl_->takeSnapshot(); }

bool Renderer::draw(View view) { return impl_->draw(view); }

void Renderer::resize() { impl_->resize(); }

std::string Renderer::deviceName() const { return impl_->deviceName(); }

} // namespace chart
