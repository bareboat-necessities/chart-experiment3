#include "renderer.hpp"

#include "chart_frag_spv.hpp"
#include "chart_vert_spv.hpp"

#include <SDL.h>
#include <SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace chart {
namespace {

constexpr auto waitForever = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t framesInFlight = 2;
constexpr VkDeviceSize pageBytes = 8U * 1024 * 1024;
constexpr VkDeviceSize cacheBudget = 128U * 1024 * 1024;
constexpr double symbolMargin = 64.0;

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
};

struct VisibleTile {
    const Tile* tile{};
    double shift{};
    ResidentTile geometry;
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
    VkImageView view{};
    VkFramebuffer framebuffer{};
    VkSemaphore presentReady{};
};

struct OrderedChart {
    const Chart* chart{};
    std::vector<const Tile*> tiles;
};

struct ChartTransform {
    std::array<float, 2> tileCenter;
    std::array<float, 2> worldToClip;
    std::array<float, 2> pixelToClip;
};

static_assert(sizeof(ChartTransform) == 24);

} // namespace

class Renderer::Impl {
public:
    explicit Impl(SDL_Window* window) : window_(window) {}
    ~Impl();

    void initialize();
    void addChart(const Chart& chart);
    bool draw(View view);
    void resize() { swapchainDirty_ = true; }
    [[nodiscard]] std::string deviceName() const { return deviceProperties_.deviceName; }

private:
    void createInstance();
    void selectDevice();
    void createDevice();
    void createFrames();
    void createPipeline(VkFormat format);
    void destroyImages();
    bool recreateSwapchain(int width, int height);
    void createImages();
    void createBuffer(Buffer& buffer, VkDeviceSize capacity, bool staging) const;
    [[nodiscard]] std::optional<std::uint32_t> memoryType(std::uint32_t allowed,
                                                          VkMemoryPropertyFlags flags) const;
    void selectTiles(View view, int width, int height);
    void prepareGeometry();
    ResidentTile uploadTile(const Tile& tile);
    void releaseUnusedPages();
    void recordUploads(Frame& frame);
    void recordChart(VkCommandBuffer commands, std::uint32_t image, View view,
                     int width, int height) const;

    SDL_Window* window_;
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
    VkPipelineLayout pipelineLayout_{};
    VkRenderPass renderPass_{};
    VkPipeline pipeline_{};
    std::vector<SwapImage> images_;
    bool swapchainDirty_{true};
    std::vector<VisibleTile> visible_;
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
        vkDeviceWaitIdle(device_);
        destroyImages();
        vkDestroyPipeline(device_, pipeline_, nullptr);
        vkDestroyRenderPass(device_, renderPass_, nullptr);
        vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
        pages_.clear();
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
    createFrames();
}

void Renderer::Impl::addChart(const Chart& chart) {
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
        return left.chart->compilationScale > right.chart->compilationScale;
    };
    charts_.insert(std::ranges::upper_bound(charts_, ordered, byScale), std::move(ordered));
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
    const VkPushConstantRange pushConstants{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(ChartTransform)};
    auto layout = vkInfo<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &pushConstants;
    check(vkCreatePipelineLayout(device_, &layout, nullptr, &pipelineLayout_), "Vulkan pipeline layout creation");
}

void Renderer::Impl::createPipeline(VkFormat format) {
    vkDestroyPipeline(device_, pipeline_, nullptr);
    vkDestroyRenderPass(device_, renderPass_, nullptr);
    pipeline_ = {};
    renderPass_ = {};

    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = format;
    colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    const VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;
    const VkSubpassDependency dependency{
        VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_DEPENDENCY_BY_REGION_BIT};
    auto renderPass = vkInfo<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    renderPass.attachmentCount = 1;
    renderPass.pAttachments = &colorAttachment;
    renderPass.subpassCount = 1;
    renderPass.pSubpasses = &subpass;
    renderPass.dependencyCount = 1;
    renderPass.pDependencies = &dependency;
    check(vkCreateRenderPass(device_, &renderPass, nullptr, &renderPass_), "Vulkan chart render pass creation");

    const Shader vertex(device_, chart_vert_spv);
    const Shader fragment(device_, chart_frag_spv);
    const VkBool32 srgb = srgbFormat(format);
    const VkSpecializationMapEntry map{0, 0, sizeof(srgb)};
    const VkSpecializationInfo specialization{1, &map, sizeof(srgb), &srgb};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex.module;
    stages[0].pName = "main";
    stages[0].pSpecializationInfo = &specialization;
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment.module;
    stages[1].pName = "main";

    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::array<VkVertexInputAttributeDescription, 3> attributes{{
        {0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, offsetX)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, rgba)},
    }};
    auto vertexInput = vkInfo<VkPipelineVertexInputStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &binding;
    vertexInput.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size());
    vertexInput.pVertexAttributeDescriptions = attributes.data();
    auto assembly = vkInfo<VkPipelineInputAssemblyStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto viewport = vkInfo<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    auto raster = vkInfo<VkPipelineRasterizationStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0F;
    auto multisample = vkInfo<VkPipelineMultisampleStateCreateInfo>(
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = VK_TRUE;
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
    pipeline.pColorBlendState = &blend;
    pipeline.pDynamicState = &dynamic;
    pipeline.layout = pipelineLayout_;
    pipeline.renderPass = renderPass_;
    check(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipeline_),
          "Vulkan chart pipeline creation");
}

void Renderer::Impl::destroyImages() {
    for (const auto& image : images_) {
        vkDestroySemaphore(device_, image.presentReady, nullptr);
        vkDestroyFramebuffer(device_, image.framebuffer, nullptr);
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
    info.clipped = VK_TRUE;
    const auto result = vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return false;
    }
    check(result, "Vulkan swapchain creation");
    if (surfaceFormat.format != format_) {
        createPipeline(surfaceFormat.format);
        format_ = surfaceFormat.format;
    }
    extent_ = extent;
    createImages();
    swapchainDirty_ = false;
    return true;
}

void Renderer::Impl::createImages() {
    const auto handles = enumerate<VkImage>([&](auto* count, auto* values) {
        return vkGetSwapchainImagesKHR(device_, swapchain_, count, values);
    }, "Vulkan swapchain image query");
    images_.resize(handles.size());
    for (std::size_t index = 0; index < handles.size(); ++index) {
        auto& entry = images_[index];
        auto view = vkInfo<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        view.image = handles[index];
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format_;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device_, &view, nullptr, &entry.view), "Vulkan chart image view creation");
        auto framebuffer = vkInfo<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        framebuffer.renderPass = renderPass_;
        framebuffer.attachmentCount = 1;
        framebuffer.pAttachments = &entry.view;
        framebuffer.width = extent_.width;
        framebuffer.height = extent_.height;
        framebuffer.layers = 1;
        check(vkCreateFramebuffer(device_, &framebuffer, nullptr, &entry.framebuffer),
              "Vulkan framebuffer creation");
        const auto semaphore = vkInfo<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        // Reacquiring this image also retires the presentation queue's wait on its semaphore.
        check(vkCreateSemaphore(device_, &semaphore, nullptr, &entry.presentReady),
              "Vulkan present-ready semaphore creation");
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

void Renderer::Impl::createBuffer(Buffer& buffer, VkDeviceSize capacity, bool staging) const {
    buffer.reset();
    buffer.device = device_;
    auto info = vkInfo<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.size = capacity;
    info.usage = staging ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                         : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    check(vkCreateBuffer(device_, &info, nullptr, &buffer.buffer), "Vulkan chart buffer creation");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, buffer.buffer, &requirements);
    constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    std::optional<std::uint32_t> type;
    if (staging) {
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

void Renderer::Impl::selectTiles(View view, int width, int height) {
    visible_.clear();
    const double halfX = (width * 0.5 + symbolMargin) * view.metersPerPixel;
    const double halfY = (height * 0.5 + symbolMargin) * view.metersPerPixel;
    for (const auto& ordered : charts_) {
        const auto& chart = *ordered.chart;
        if (!chart.bounds.valid()) {
            continue;
        }
        const double nearest = std::round((view.center.x - chart.bounds.center().x) / worldWidth);
        for (int copy = -1; copy <= 1; ++copy) {
            const double shift = (nearest + copy) * worldWidth;
            const Bounds visibleBounds{view.center.x - shift - halfX, view.center.y - halfY,
                                       view.center.x - shift + halfX, view.center.y + halfY};
            if (!chart.bounds.intersects(visibleBounds)) {
                continue;
            }
            for (const auto* tile : ordered.tiles) {
                if (tile->bounds.intersects(visibleBounds) &&
                    (tile->maxMetersPerPixel == 0 || view.metersPerPixel <= tile->maxMetersPerPixel)) {
                    visible_.push_back({tile, shift, {}});
                }
            }
        }
    }
}

void Renderer::Impl::prepareGeometry() {
    uploads_.clear();
    uploadBytes_ = 0;
    // Mark existing pages first so trimming cannot remove one needed later this frame.
    for (auto& draw : visible_) {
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
        auto next = std::make_unique<Page>();
        createBuffer(next->geometry, std::max(pageBytes, size), false);
        cachedBytes_ += next->geometry.capacity;
        page = pages_.emplace_back(std::move(next)).get();
    }
    if (page->geometry.mapped) {
        std::memcpy(page->geometry.mapped + page->used, tile.vertices.data(), size);
    } else {
        uploads_.push_back({page, tile.vertices, {uploadBytes_, page->used, size}});
        uploadBytes_ += size;
    }
    const ResidentTile geometry{page, static_cast<std::uint32_t>(page->used / sizeof(Vertex))};
    page->used += size;
    page->lastUse = serial_;
    page->tiles.push_back(&tile);
    resident_.emplace(&tile, geometry);
    return geometry;
}

void Renderer::Impl::releaseUnusedPages() {
    // Graphics fence signal operations also cover earlier submissions to that queue.
    // The current viewport can exceed the budget, in which case visible pages are kept.
    while (cachedBytes_ > cacheBudget) {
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
        createBuffer(frame.staging, capacity, true);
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

void Renderer::Impl::recordChart(VkCommandBuffer commands, std::uint32_t image, View view,
                                 int width, int height) const {
    const VkClearValue clear{{{clearChannel(218, format_), clearChannel(226, format_),
                               clearChannel(226, format_), 1.0F}}};
    auto render = vkInfo<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
    render.renderPass = renderPass_;
    render.framebuffer = images_[image].framebuffer;
    render.renderArea = {{0, 0}, extent_};
    render.clearValueCount = 1;
    render.pClearValues = &clear;
    vkCmdBeginRenderPass(commands, &render, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    const VkViewport viewport{0, 0, static_cast<float>(extent_.width), static_cast<float>(extent_.height), 0, 1};
    vkCmdSetViewport(commands, 0, 1, &viewport);
    vkCmdSetScissor(commands, 0, 1, &render.renderArea);

    const double scaleX = 2.0 / (width * view.metersPerPixel);
    const double scaleY = -2.0 / (height * view.metersPerPixel);
    const VkDeviceSize bufferOffset{};
    const Page* boundPage{};
    for (std::size_t index = 0; index < visible_.size();) {
        const auto& draw = visible_[index++];
        auto count = static_cast<std::uint32_t>(draw.tile->vertices.size());
        // Contiguous tiles with identical transforms can share a draw without changing paint order.
        while (index < visible_.size()) {
            const auto& next = visible_[index];
            if (next.geometry.page != draw.geometry.page || next.shift != draw.shift ||
                next.tile->origin.x != draw.tile->origin.x || next.tile->origin.y != draw.tile->origin.y ||
                next.geometry.firstVertex != draw.geometry.firstVertex + count) {
                break;
            }
            count += static_cast<std::uint32_t>(next.tile->vertices.size());
            ++index;
        }
        if (boundPage != draw.geometry.page) {
            boundPage = draw.geometry.page;
            vkCmdBindVertexBuffers(commands, 0, 1, &boundPage->geometry.buffer, &bufferOffset);
        }
        const ChartTransform transform{{
            static_cast<float>((draw.tile->origin.x + draw.shift - view.center.x) * scaleX),
            static_cast<float>((draw.tile->origin.y - view.center.y) * scaleY)},
            {static_cast<float>(scaleX), static_cast<float>(scaleY)},
            {2.0F / static_cast<float>(width), -2.0F / static_cast<float>(height)}};
        vkCmdPushConstants(commands, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform);
        vkCmdDraw(commands, count, 1, draw.geometry.firstVertex, 0);
    }
    vkCmdEndRenderPass(commands);
}

bool Renderer::Impl::draw(View view) {
    if (!std::isfinite(view.center.x) || !std::isfinite(view.center.y) ||
        !std::isfinite(view.metersPerPixel) || view.metersPerPixel <= 0) {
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
    if (swapchainDirty_ && !recreateSwapchain(drawableWidth, drawableHeight)) {
        return false;
    }
    auto& frame = frames_[frameIndex_];
    check(vkWaitForFences(device_, 1, &frame.ready, VK_TRUE, waitForever), "Vulkan frame fence wait");
    completedSerial_ = std::max(completedSerial_, frame.serial);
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
    selectTiles(view, width, height);
    prepareGeometry();
    check(vkResetCommandBuffer(frame.commands, 0), "Vulkan command buffer reset");
    auto begin = vkInfo<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(frame.commands, &begin), "Vulkan frame command buffer begin");
    recordUploads(frame);
    recordChart(frame.commands, index, view, width, height);
    check(vkEndCommandBuffer(frame.commands), "Vulkan frame command buffer end");
    check(vkResetFences(device_, 1, &frame.ready), "Vulkan frame fence reset");
    const auto& image = images_[index];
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

    auto present = vkInfo<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &image.presentReady;
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain_;
    present.pImageIndices = &index;
    const auto result = vkQueuePresentKHR(presentQueue_, &present);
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
    return true;
}

Renderer::Renderer(SDL_Window* window) : impl_(std::make_unique<Impl>(window)) {
    impl_->initialize();
}

Renderer::~Renderer() = default;

void Renderer::addChart(const Chart& chart) { impl_->addChart(chart); }

bool Renderer::draw(View view) { return impl_->draw(view); }

void Renderer::resize() { impl_->resize(); }

std::string Renderer::deviceName() const { return impl_->deviceName(); }

} // namespace chart
