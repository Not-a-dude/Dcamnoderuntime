#include "vk_context.h"

#include <android/log.h>
#include <dlfcn.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
constexpr const char* kTag = "DcamVkContext";

using PFN_vk_icdNegotiateLoaderICDInterfaceVersion = VkResult(VKAPI_PTR*)(uint32_t* pSupportedVersion);

} // namespace

VkContextManager::~VkContextManager() {
    destroy();
}

DcamStatus VkContextManager::requestExtensions(const char* const* extensions, uint32_t count) {
    if (count > 0 && !extensions) {
        return DCAM_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return DCAM_ERROR_BAD_STATE;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (extensions[i] && extensions[i][0] != '\0') {
            requested_extensions_.emplace_back(extensions[i]);
        }
    }
    return DCAM_OK;
}

DcamStatus VkContextManager::getContext(DcamVulkanContext* out_vk) {
    if (!out_vk || out_vk->struct_size < sizeof(DcamVulkanContext)) {
        return DCAM_ERROR_INVALID_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ && !failed_) {
        if (!initLocked()) {
            failed_ = true;
            return DCAM_ERROR_UNSUPPORTED;
        }
        initialized_ = true;
    }
    if (failed_) {
        return DCAM_ERROR_UNSUPPORTED;
    }

    out_vk->instance = instance_;
    out_vk->physical_device = physical_device_;
    out_vk->device = device_;
    out_vk->compute_queue = compute_queue_;
    out_vk->graphics_queue = graphics_queue_;
    out_vk->compute_queue_family = compute_queue_family_;
    out_vk->graphics_queue_family = graphics_queue_family_;
    out_vk->api_version = api_version_;
    out_vk->get_instance_proc_addr = get_instance_proc_addr_;
    out_vk->get_device_proc_addr = get_device_proc_addr_;
    out_vk->driver_name = {driver_name_.data(), static_cast<uint32_t>(driver_name_.size())};
    return DCAM_OK;
}

bool VkContextManager::initLocked() {
    const char* custom_icd = std::getenv("DCAM_VK_ICD");
    bool using_custom_icd = (custom_icd != nullptr && custom_icd[0] != '\0');

    if (using_custom_icd) {
        icd_lib_ = dlopen(custom_icd, RTLD_NOW | RTLD_LOCAL);
        if (!icd_lib_) {
            __android_log_print(ANDROID_LOG_WARN, kTag,
                                "Failed to dlopen custom ICD '%s': %s. Falling back to libvulkan.so",
                                custom_icd, dlerror());
            using_custom_icd = false;
        } else {
            driver_name_ = custom_icd;
        }
    }

    if (!icd_lib_) {
        icd_lib_ = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!icd_lib_) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to dlopen libvulkan.so: %s", dlerror());
            return false;
        }
        driver_name_ = "system";
    }

    PFN_vkGetInstanceProcAddr gipa = nullptr;
    if (using_custom_icd) {
        auto negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
                dlsym(icd_lib_, "vk_icdNegotiateLoaderICDInterfaceVersion"));
        if (negotiate) {
            uint32_t ver = 7;
            negotiate(&ver);
        }
        gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                dlsym(icd_lib_, "vk_icdGetInstanceProcAddr"));
    }
    if (!gipa) {
        gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                dlsym(icd_lib_, "vkGetInstanceProcAddr"));
    }
    if (!gipa) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "Failed to resolve vkGetInstanceProcAddr");
        return false;
    }
    get_instance_proc_addr_ = reinterpret_cast<void*>(gipa);

    auto enum_inst_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(
            gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    auto enum_inst_ver = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));

    if (!create_instance) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "vkCreateInstance not found");
        return false;
    }

    uint32_t inst_api_version = VK_API_VERSION_1_1;
    if (enum_inst_ver) {
        uint32_t supported = 0;
        if (enum_inst_ver(&supported) == VK_SUCCESS && supported >= VK_API_VERSION_1_1) {
            inst_api_version = supported;
        }
    }

    std::vector<VkExtensionProperties> avail_inst_exts;
    if (enum_inst_ext) {
        uint32_t count = 0;
        if (enum_inst_ext(nullptr, &count, nullptr) == VK_SUCCESS && count > 0) {
            avail_inst_exts.resize(count);
            enum_inst_ext(nullptr, &count, avail_inst_exts.data());
        }
    }
    std::vector<const char*> enabled_inst_exts;
    enabled_inst_exts.reserve(avail_inst_exts.size());
    for (const auto& ext : avail_inst_exts) {
        enabled_inst_exts.push_back(ext.extensionName);
    }

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "DcamNodeRuntime";
    app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.pEngineName = "Dcam";
    app_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.apiVersion = inst_api_version;

    VkInstanceCreateInfo inst_ci{};
    inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_ci.pApplicationInfo = &app_info;
    inst_ci.enabledExtensionCount = static_cast<uint32_t>(enabled_inst_exts.size());
    inst_ci.ppEnabledExtensionNames = enabled_inst_exts.empty() ? nullptr : enabled_inst_exts.data();

    VkInstance vk_inst = VK_NULL_HANDLE;
    VkResult res = create_instance(&inst_ci, nullptr, &vk_inst);
    if (res != VK_SUCCESS || vk_inst == VK_NULL_HANDLE) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "vkCreateInstance failed: %d", res);
        return false;
    }
    instance_ = vk_inst;

    auto enum_phys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
            gipa(vk_inst, "vkEnumeratePhysicalDevices"));
    auto get_phys_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            gipa(vk_inst, "vkGetPhysicalDeviceProperties"));
    auto get_queue_families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            gipa(vk_inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto enum_dev_ext = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
            gipa(vk_inst, "vkEnumerateDeviceExtensionProperties"));
    auto create_device = reinterpret_cast<PFN_vkCreateDevice>(
            gipa(vk_inst, "vkCreateDevice"));
    auto get_features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            gipa(vk_inst, "vkGetPhysicalDeviceFeatures2"));

    uint32_t gpu_count = 0;
    if (!enum_phys || enum_phys(vk_inst, &gpu_count, nullptr) != VK_SUCCESS || gpu_count == 0) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "No Vulkan physical devices found");
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(gpu_count);
    enum_phys(vk_inst, &gpu_count, gpus.data());

    VkPhysicalDevice chosen_gpu = gpus[0];
    VkPhysicalDeviceProperties chosen_props{};
    get_phys_props(chosen_gpu, &chosen_props);
    for (VkPhysicalDevice gpu : gpus) {
        VkPhysicalDeviceProperties props{};
        get_phys_props(gpu, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
            (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
             chosen_props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) {
            chosen_gpu = gpu;
            chosen_props = props;
        }
    }
    physical_device_ = chosen_gpu;
    api_version_ = std::min(inst_api_version, chosen_props.apiVersion);

    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "Selected GPU: %s (driver=%s, api=%u.%u.%u)",
                        chosen_props.deviceName, driver_name_.c_str(),
                        VK_VERSION_MAJOR(api_version_),
                        VK_VERSION_MINOR(api_version_),
                        VK_VERSION_PATCH(api_version_));

    uint32_t qf_count = 0;
    get_queue_families(chosen_gpu, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    get_queue_families(chosen_gpu, &qf_count, qfs.data());

    uint32_t compute_qf = UINT32_MAX;
    uint32_t graphics_qf = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && compute_qf == UINT32_MAX) {
            compute_qf = i;
        }
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && graphics_qf == UINT32_MAX) {
            graphics_qf = i;
        }
    }
    if (compute_qf == UINT32_MAX) compute_qf = 0;
    if (graphics_qf == UINT32_MAX) graphics_qf = compute_qf;
    compute_queue_family_ = compute_qf;
    graphics_queue_family_ = graphics_qf;

    float priority = 1.0f;
    std::vector<VkDeviceQueueCreateInfo> queue_cis;
    VkDeviceQueueCreateInfo qci_compute{};
    qci_compute.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci_compute.queueFamilyIndex = compute_qf;
    qci_compute.queueCount = 1;
    qci_compute.pQueuePriorities = &priority;
    queue_cis.push_back(qci_compute);

    if (graphics_qf != compute_qf) {
        VkDeviceQueueCreateInfo qci_gfx{};
        qci_gfx.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci_gfx.queueFamilyIndex = graphics_qf;
        qci_gfx.queueCount = 1;
        qci_gfx.pQueuePriorities = &priority;
        queue_cis.push_back(qci_gfx);
    }

    std::vector<VkExtensionProperties> avail_dev_exts;
    if (enum_dev_ext) {
        uint32_t count = 0;
        if (enum_dev_ext(chosen_gpu, nullptr, &count, nullptr) == VK_SUCCESS && count > 0) {
            avail_dev_exts.resize(count);
            enum_dev_ext(chosen_gpu, nullptr, &count, avail_dev_exts.data());
        }
    }

    static constexpr const char* kBaselineDevExts[] = {
        "VK_ANDROID_external_memory_android_hardware_buffer",
        "VK_KHR_external_memory",
        "VK_KHR_external_semaphore",
        "VK_KHR_external_semaphore_fd",
        "VK_KHR_sampler_ycbcr_conversion",
        "VK_KHR_dedicated_allocation",
        "VK_KHR_get_memory_requirements2",
        "VK_KHR_bind_memory2",
        "VK_KHR_maintenance1",
    };

    auto is_supported = [&](const char* name) {
        for (const auto& ext : avail_dev_exts) {
            if (std::strcmp(ext.extensionName, name) == 0) return true;
        }
        return false;
    };

    std::vector<const char*> enabled_dev_exts;
    auto try_add_ext = [&](const char* name) {
        if (!is_supported(name)) return;
        for (const char* existing : enabled_dev_exts) {
            if (std::strcmp(existing, name) == 0) return;
        }
        enabled_dev_exts.push_back(name);
    };

    for (const char* ext : kBaselineDevExts) {
        try_add_ext(ext);
    }
    for (const auto& ext : requested_extensions_) {
        try_add_ext(ext.c_str());
    }

    VkPhysicalDeviceVulkan13Features feat13{};
    feat13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features feat12{};
    feat12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan11Features feat11{};
    feat11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    VkPhysicalDeviceFeatures2 feat2{};
    feat2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

    if (api_version_ >= VK_API_VERSION_1_3) {
        feat12.pNext = &feat13;
    }
    if (api_version_ >= VK_API_VERSION_1_2) {
        feat11.pNext = &feat12;
        feat2.pNext = &feat11;
    }
    if (get_features2) {
        get_features2(chosen_gpu, &feat2);
        feat2.features.robustBufferAccess = VK_FALSE;
    }

    VkDeviceCreateInfo dev_ci{};
    dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_ci.pNext = get_features2 ? &feat2 : nullptr;
    dev_ci.queueCreateInfoCount = static_cast<uint32_t>(queue_cis.size());
    dev_ci.pQueueCreateInfos = queue_cis.data();
    dev_ci.enabledExtensionCount = static_cast<uint32_t>(enabled_dev_exts.size());
    dev_ci.ppEnabledExtensionNames = enabled_dev_exts.empty() ? nullptr : enabled_dev_exts.data();

    VkDevice vk_dev = VK_NULL_HANDLE;
    res = create_device(chosen_gpu, &dev_ci, nullptr, &vk_dev);
    if (res != VK_SUCCESS || vk_dev == VK_NULL_HANDLE) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "vkCreateDevice failed: %d", res);
        return false;
    }
    device_ = vk_dev;

    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(vk_inst, "vkGetDeviceProcAddr"));
    get_device_proc_addr_ = reinterpret_cast<void*>(gdpa);

    auto get_queue = gdpa
            ? reinterpret_cast<PFN_vkGetDeviceQueue>(gdpa(vk_dev, "vkGetDeviceQueue"))
            : reinterpret_cast<PFN_vkGetDeviceQueue>(gipa(vk_inst, "vkGetDeviceQueue"));
    if (get_queue) {
        VkQueue cq = VK_NULL_HANDLE;
        get_queue(vk_dev, compute_qf, 0, &cq);
        compute_queue_ = cq;

        if (graphics_qf == compute_qf) {
            graphics_queue_ = cq;
        } else {
            VkQueue gq = VK_NULL_HANDLE;
            get_queue(vk_dev, graphics_qf, 0, &gq);
            graphics_queue_ = gq;
        }
    }

    return true;
}

void VkContextManager::destroy() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_ && get_instance_proc_addr_) {
        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(get_instance_proc_addr_);
        auto vk_inst = reinterpret_cast<VkInstance>(instance_);
        if (device_) {
            auto destroy_dev = reinterpret_cast<PFN_vkDestroyDevice>(gipa(vk_inst, "vkDestroyDevice"));
            if (destroy_dev) destroy_dev(reinterpret_cast<VkDevice>(device_), nullptr);
            device_ = nullptr;
        }
        if (vk_inst) {
            auto destroy_inst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(vk_inst, "vkDestroyInstance"));
            if (destroy_inst) destroy_inst(vk_inst, nullptr);
            instance_ = nullptr;
        }
    }
    if (icd_lib_) {
        dlclose(icd_lib_);
        icd_lib_ = nullptr;
    }
    initialized_ = false;
    failed_ = false;
}
