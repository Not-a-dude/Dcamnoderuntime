#pragma once

#include <dcam_node_abi.h>

#include <mutex>
#include <string>
#include <vector>

class VkContextManager {
public:
    VkContextManager() = default;
    ~VkContextManager();

    VkContextManager(const VkContextManager&) = delete;
    VkContextManager& operator=(const VkContextManager&) = delete;

    // Lazily initializes Vulkan (loading custom ICD if DCAM_VK_ICD is set,
    // otherwise system libvulkan.so) and fills out_vk.
    DcamStatus getContext(DcamVulkanContext* out_vk);

    // Declares device extensions requested by a node before VkDevice creation.
    DcamStatus requestExtensions(const char* const* extensions, uint32_t count);

    void destroy();

private:
    bool initLocked();

    std::mutex mutex_;
    bool initialized_ = false;
    bool failed_ = false;

    void* icd_lib_ = nullptr;
    std::string driver_name_;
    std::vector<std::string> requested_extensions_;

    void* instance_ = nullptr;
    void* physical_device_ = nullptr;
    void* device_ = nullptr;
    void* compute_queue_ = nullptr;
    void* graphics_queue_ = nullptr;
    uint32_t compute_queue_family_ = 0;
    uint32_t graphics_queue_family_ = 0;
    uint32_t api_version_ = 0;

    void* get_instance_proc_addr_ = nullptr;
    void* get_device_proc_addr_ = nullptr;
};
