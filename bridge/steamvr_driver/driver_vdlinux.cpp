#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <openvr_driver.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "vr_shm.h"

static_assert(sizeof(VdVrShmHeader) == 400, "VdVrShmHeader size mismatch with VdLinuxBridge.cs");

namespace {

static constexpr uint32_t kDrmFormatARGB8888 = 0x34325241u; /* BGRA8 */
static constexpr uint32_t kDrmFormatABGR8888 = 0x34324241u; /* RGBA8 */
static constexpr uint64_t kDrmModLinear      = 0ULL;
static constexpr uint64_t kDrmModInvalid     = 0x00ffffffffffffffULL;

/* Matches VirtualDesktop.Interfaces.ControllerButtonFlags / ControllerTouchFlags */
static constexpr int16_t kBtnA        = 0x0001;
static constexpr int16_t kBtnB        = 0x0002;
static constexpr int16_t kBtnX        = 0x0004;
static constexpr int16_t kBtnY        = 0x0008;
static constexpr int16_t kBtnRThumb   = 0x0010;
static constexpr int16_t kBtnRTrigger = 0x0020;
static constexpr int16_t kBtnRGrip    = 0x0040;
static constexpr int16_t kBtnLThumb   = 0x0080;
static constexpr int16_t kBtnLTrigger = 0x0100;
static constexpr int16_t kBtnLGrip    = 0x0200;
static constexpr int16_t kBtnEnter    = 0x0400; /* Menu / System on left */
static constexpr int16_t kBtnBack     = 0x0800;

static constexpr int16_t kTouchA         = 0x0001;
static constexpr int16_t kTouchB         = 0x0002;
static constexpr int16_t kTouchX         = 0x0004;
static constexpr int16_t kTouchY         = 0x0008;
static constexpr int16_t kTouchRThumb    = 0x0010;
static constexpr int16_t kTouchRTrigger  = 0x0020;
static constexpr int16_t kTouchRRest     = 0x0040;
static constexpr int16_t kTouchLThumb    = 0x0080;
static constexpr int16_t kTouchLTrigger  = 0x0100;
static constexpr int16_t kTouchLRest     = 0x0200;

static void DriverLog(const char *fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (vr::VRDriverLog()) {
        vr::VRDriverLog()->Log(buf);
    }
    fprintf(stderr, "[driver_vdlinux] %s\n", buf);
}

static float FloorOffsetMeters(const VdVrShmHeader *hdr)
{
    if (hdr) {
        float eh = fabsf(hdr->floor_height);
        if (eh > 0.3f && eh < 2.5f) return eh;
    }
    return 1.60f;
}

/* Map Virtual Desktop HmdModel ID to SteamVR display names & controller render models */
static const char *HmdModelDisplayName(int32_t model)
{
    switch (model) {
        case 3:  return "Oculus Quest (Virtual Desktop)";
        case 4:  return "Oculus Quest 2 (Virtual Desktop)";
        case 5:  return "Meta Quest Pro (Virtual Desktop)";
        case 6:  return "Pico 4 / Standalone VR (Virtual Desktop)";
        case 7:  return "Meta Quest 3 (Virtual Desktop)";
        case 8:  return "Meta Quest 3S (Virtual Desktop)";
        case 9:  return "Pico 4 Ultra (Virtual Desktop)";
        default: return "VR Headset (Virtual Desktop)";
    }
}

static const char *ControllerDisplayName(int32_t model, int hand)
{
    switch (model) {
        case 3:  return hand == 0 ? "Oculus Quest (Left Controller)" : "Oculus Quest (Right Controller)";
        case 4:  return hand == 0 ? "Oculus Quest 2 (Left Controller)" : "Oculus Quest 2 (Right Controller)";
        case 5:  return hand == 0 ? "Meta Quest Pro (Left Controller)" : "Meta Quest Pro (Right Controller)";
        case 7:  return hand == 0 ? "Meta Quest 3 (Left Controller)" : "Meta Quest 3 (Right Controller)";
        case 8:  return hand == 0 ? "Meta Quest 3S (Left Controller)" : "Meta Quest 3S (Right Controller)";
        case 9:  return hand == 0 ? "Pico 4 Ultra (Left Controller)" : "Pico 4 Ultra (Right Controller)";
        default: return hand == 0 ? "Touch Controller (Left)" : "Touch Controller (Right)";
    }
}

static const char *ControllerRenderModelName(int32_t model, int hand)
{
    switch (model) {
        case 3:
            return hand == 0 ? "oculus_quest_controller_left" : "oculus_quest_controller_right";
        case 5:
            return hand == 0 ? "oculus_quest_pro_controller_left" : "oculus_quest_pro_controller_right";
        case 7:
        case 8:
        case 9:
            return hand == 0 ? "oculus_quest_plus_controller_left" : "oculus_quest_plus_controller_right";
        case 4:
        case 6:
        default:
            return hand == 0 ? "oculus_quest2_controller_left" : "oculus_quest2_controller_right";
    }
}

static vr::HmdQuaternion_t QuatMul(const vr::HmdQuaternion_t &a, const vr::HmdQuaternion_t &b)
{
    vr::HmdQuaternion_t r;
    r.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
    r.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
    r.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
    r.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
    return r;
}

static vr::HmdQuaternion_t Mat34ToQuat(const vr::HmdMatrix34_t &m)
{
    vr::HmdQuaternion_t q{};
    double tr = m.m[0][0] + m.m[1][1] + m.m[2][2];
    if (tr > 0.0) {
        double s = sqrt(tr + 1.0) * 2.0;
        q.w = 0.25 * s;
        q.x = (m.m[2][1] - m.m[1][2]) / s;
        q.y = (m.m[0][2] - m.m[2][0]) / s;
        q.z = (m.m[1][0] - m.m[0][1]) / s;
    } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
        double s = sqrt(1.0 + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2.0;
        q.w = (m.m[2][1] - m.m[1][2]) / s;
        q.x = 0.25 * s;
        q.y = (m.m[0][1] + m.m[1][0]) / s;
        q.z = (m.m[0][2] + m.m[2][0]) / s;
    } else if (m.m[1][1] > m.m[2][2]) {
        double s = sqrt(1.0 + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2.0;
        q.w = (m.m[0][2] - m.m[2][0]) / s;
        q.x = (m.m[0][1] + m.m[1][0]) / s;
        q.y = 0.25 * s;
        q.z = (m.m[1][2] + m.m[2][1]) / s;
    } else {
        double s = sqrt(1.0 + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2.0;
        q.w = (m.m[1][0] - m.m[0][1]) / s;
        q.x = (m.m[0][2] + m.m[2][0]) / s;
        q.y = (m.m[1][2] + m.m[2][1]) / s;
        q.z = 0.25 * s;
    }
    return q;
}

static uint64_t NowNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct SwapImage {
    vr::SharedTextureHandle_t handle = 0;
    uint32_t pid = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat vkFormat = VK_FORMAT_R8G8B8A8_SRGB;
    int isRgba = 1;
    int dmabufFd = -1;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    int groupId = 0;
};

struct SwapGroup {
    vr::SharedTextureHandle_t handles[3] = { 0, 0, 0 };
    uint32_t pid = 0;
    uint32_t nextIdx = 0;
};

class VulkanBridge {
public:
    bool Init()
    {
        if (m_device != VK_NULL_HANDLE) return true;

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "driver_vdlinux";
        appInfo.apiVersion = VK_API_VERSION_1_2;

        VkInstanceCreateInfo instInfo{};
        instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        instInfo.pApplicationInfo = &appInfo;

        if (vkCreateInstance(&instInfo, nullptr, &m_instance) != VK_SUCCESS) {
            DriverLog("vkCreateInstance failed");
            return false;
        }

        uint32_t devCount = 0;
        vkEnumeratePhysicalDevices(m_instance, &devCount, nullptr);
        if (devCount == 0) {
            DriverLog("No Vulkan physical devices found");
            return false;
        }
        std::vector<VkPhysicalDevice> devs(devCount);
        vkEnumeratePhysicalDevices(m_instance, &devCount, devs.data());

        m_physDev = devs[0];
        for (VkPhysicalDevice d : devs) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(d, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                m_physDev = d;
                break;
            }
        }
        VkPhysicalDeviceProperties chosenProps{};
        vkGetPhysicalDeviceProperties(m_physDev, &chosenProps);
        DriverLog("Vulkan physical device: %s", chosenProps.deviceName);

        uint32_t qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(m_physDev, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> qProps(qCount);
        vkGetPhysicalDeviceQueueFamilyProperties(m_physDev, &qCount, qProps.data());
        m_queueFamily = 0;
        for (uint32_t i = 0; i < qCount; i++) {
            if (qProps[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT)) {
                m_queueFamily = i;
                break;
            }
        }

        float qPrio = 1.0f;
        VkDeviceQueueCreateInfo qInfo{};
        qInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qInfo.queueFamilyIndex = m_queueFamily;
        qInfo.queueCount = 1;
        qInfo.pQueuePriorities = &qPrio;

        const char *exts[] = {
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
            VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
            VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
            VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
            VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
            VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
            VK_KHR_MAINTENANCE1_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
            VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME
        };

        /* Check which extensions are actually available */
        uint32_t availCount = 0;
        vkEnumerateDeviceExtensionProperties(m_physDev, nullptr, &availCount, nullptr);
        std::vector<VkExtensionProperties> avail(availCount);
        vkEnumerateDeviceExtensionProperties(m_physDev, nullptr, &availCount, avail.data());
        std::vector<const char *> enabledExts;
        for (const char *req : exts) {
            for (const auto &ep : avail) {
                if (strcmp(ep.extensionName, req) == 0) {
                    enabledExts.push_back(req);
                    break;
                }
            }
        }

        VkPhysicalDeviceTimelineSemaphoreFeatures tlFeat{};
        tlFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        tlFeat.timelineSemaphore = VK_TRUE;

        VkDeviceCreateInfo devInfo{};
        devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        devInfo.pNext = &tlFeat;
        devInfo.queueCreateInfoCount = 1;
        devInfo.pQueueCreateInfos = &qInfo;
        devInfo.enabledExtensionCount = (uint32_t)enabledExts.size();
        devInfo.ppEnabledExtensionNames = enabledExts.data();

        if (vkCreateDevice(m_physDev, &devInfo, nullptr, &m_device) != VK_SUCCESS) {
            DriverLog("vkCreateDevice failed");
            return false;
        }
        vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);

        m_pfnGetMemoryFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(m_device, "vkGetMemoryFdKHR");
        m_pfnGetDrmModProps = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)
            vkGetDeviceProcAddr(m_device, "vkGetImageDrmFormatModifierPropertiesEXT");
        m_pfnImportSemFd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(m_device, "vkImportSemaphoreFdKHR");
        m_pfnGetSemCounter = (PFN_vkGetSemaphoreCounterValueKHR)vkGetDeviceProcAddr(m_device, "vkGetSemaphoreCounterValueKHR");
        if (!m_pfnGetSemCounter) m_pfnGetSemCounter = (PFN_vkGetSemaphoreCounterValueKHR)vkGetDeviceProcAddr(m_device, "vkGetSemaphoreCounterValue");
        m_pfnSignalSem = (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(m_device, "vkSignalSemaphoreKHR");
        if (!m_pfnSignalSem) m_pfnSignalSem = (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(m_device, "vkSignalSemaphore");

        VkCommandPoolCreateInfo cpInfo{};
        cpInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpInfo.queueFamilyIndex = m_queueFamily;
        if (vkCreateCommandPool(m_device, &cpInfo, nullptr, &m_cmdPool) != VK_SUCCESS) {
            DriverLog("vkCreateCommandPool failed");
            return false;
        }

        VkCommandBufferAllocateInfo cbInfo{};
        cbInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbInfo.commandPool = m_cmdPool;
        cbInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbInfo.commandBufferCount = 1;
        vkAllocateCommandBuffers(m_device, &cbInfo, &m_cmdBuf);

        VkFenceCreateInfo fInfo{};
        fInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        vkCreateFence(m_device, &fInfo, nullptr, &m_fence);

        DriverLog("VulkanBridge initialized (queueFamily=%u, getMemFd=%p, getDrmMod=%p)",
                  m_queueFamily, (void *)m_pfnGetMemoryFd, (void *)m_pfnGetDrmModProps);
        return m_pfnGetMemoryFd != nullptr;
    }

    void Shutdown(vr::IVRIPCResourceManagerClient *ipc)
    {
        std::lock_guard<std::mutex> lk(m_lock);
        if (m_device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(m_device);
        }
        for (auto &kv : m_images) {
            if (ipc && kv.second.handle) ipc->UnrefResource(kv.second.handle);
            if (kv.second.dmabufFd >= 0) close(kv.second.dmabufFd);
            if (kv.second.image) vkDestroyImage(m_device, kv.second.image, nullptr);
            if (kv.second.memory) vkFreeMemory(m_device, kv.second.memory, nullptr);
        }
        m_images.clear();
        m_groups.clear();

        for (auto &kv : m_syncSems) {
            if (ipc && kv.first) ipc->UnrefResource(kv.first);
            if (kv.second) vkDestroySemaphore(m_device, kv.second, nullptr);
        }
        m_syncSems.clear();
        DestroyBlitLocked();
        DestroyStagingLocked();
        if (m_fence) { vkDestroyFence(m_device, m_fence, nullptr); m_fence = VK_NULL_HANDLE; }
        if (m_cmdPool) { vkDestroyCommandPool(m_device, m_cmdPool, nullptr); m_cmdPool = VK_NULL_HANDLE; }
        if (m_device) { vkDestroyDevice(m_device, nullptr); m_device = VK_NULL_HANDLE; }
        if (m_instance) { vkDestroyInstance(m_instance, nullptr); m_instance = VK_NULL_HANDLE; }
    }

    bool CreateSwapSet(uint32_t pid, const vr::IVRDriverDirectModeComponent::SwapTextureSetDesc_t *desc,
                       vr::IVRDriverDirectModeComponent::SwapTextureSet_t *outSet,
                       vr::IVRIPCResourceManagerClient *ipc)
    {
        std::lock_guard<std::mutex> lk(m_lock);
        if (!Init() || !ipc) return false;

        VkFormat vkFmt = VK_FORMAT_R8G8B8A8_SRGB;
        uint32_t drmFmt = kDrmFormatABGR8888;
        int isRgba = 1;
        MapFormat(desc->nFormat, &vkFmt, &drmFmt, &isRgba);

        int gid = ++m_nextGroupId;
        SwapGroup grp{};
        grp.pid = pid;
        grp.nextIdx = 0;

        for (int i = 0; i < 3; i++) {
            SwapImage si{};
            si.pid = pid;
            si.width = desc->nWidth;
            si.height = desc->nHeight;
            si.vkFormat = vkFmt;
            si.isRgba = isRgba;
            si.groupId = gid;

            if (!CreateOneSharedVulkanImage(si, ipc)) {
                DriverLog("CreateOneSharedVulkanImage failed for slot %d (%ux%u fmt=%u)",
                          i, desc->nWidth, desc->nHeight, desc->nFormat);
                for (int j = 0; j < i; j++) {
                    auto it = m_images.find(grp.handles[j]);
                    if (it != m_images.end()) {
                        ipc->UnrefResource(it->second.handle);
                        if (it->second.dmabufFd >= 0) close(it->second.dmabufFd);
                        vkDestroyImage(m_device, it->second.image, nullptr);
                        vkFreeMemory(m_device, it->second.memory, nullptr);
                        m_images.erase(it);
                    }
                }
                return false;
            }
            grp.handles[i] = si.handle;
            outSet->rSharedTextureHandles[i] = si.handle;
            m_images[si.handle] = si;
        }
        outSet->unTextureFlags = 0;
        m_groups[gid] = grp;

        DriverLog("CreateSwapTextureSet pid=%u %ux%u reqFmt=%u -> vkFmt=%d isRgba=%d handles=[0x%llx, 0x%llx, 0x%llx]",
                  pid, desc->nWidth, desc->nHeight, desc->nFormat, (int)vkFmt, isRgba,
                  (unsigned long long)grp.handles[0],
                  (unsigned long long)grp.handles[1],
                  (unsigned long long)grp.handles[2]);
        return true;
    }

    void DestroySwapSet(vr::SharedTextureHandle_t h, vr::IVRIPCResourceManagerClient *ipc)
    {
        std::lock_guard<std::mutex> lk(m_lock);
        auto it = m_images.find(h);
        if (it == m_images.end()) return;
        int gid = it->second.groupId;
        DestroyGroupLocked(gid, ipc);
    }

    void DestroyAllForPid(uint32_t pid, vr::IVRIPCResourceManagerClient *ipc)
    {
        std::lock_guard<std::mutex> lk(m_lock);
        std::vector<int> gids;
        for (const auto &kv : m_groups) {
            if (kv.second.pid == pid) gids.push_back(kv.first);
        }
        for (int gid : gids) DestroyGroupLocked(gid, ipc);
    }

    void NextIndices(vr::SharedTextureHandle_t handles[2], uint32_t (*pIndices)[2])
    {
        std::lock_guard<std::mutex> lk(m_lock);
        for (int e = 0; e < 2; e++) {
            auto it = m_images.find(handles[e]);
            if (it != m_images.end()) {
                auto git = m_groups.find(it->second.groupId);
                if (git != m_groups.end()) {
                    (*pIndices)[e] = git->second.nextIdx;
                    git->second.nextIdx = (git->second.nextIdx + 1) % 3;
                    continue;
                }
            }
            (*pIndices)[e] = ((*pIndices)[e] + 1) % 3;
        }
    }

    bool CopyEyesToShm(vr::SharedTextureHandle_t leftH, vr::SharedTextureHandle_t rightH,
                       const vr::VRTextureBounds_t &boundsL, const vr::VRTextureBounds_t &boundsR,
                       uint32_t slot, uint8_t *shmMem, VdVrShmHeader *hdr,
                       double *outPollMs = nullptr, double *outGpuMs = nullptr, double *outMemcpyMs = nullptr)
    {
        std::lock_guard<std::mutex> lk(m_lock);
        auto itL = m_images.find(leftH);
        auto itR = m_images.find(rightH);
        if (itL == m_images.end() || itR == m_images.end()) return false;

        const SwapImage &imgL = itL->second;
        const SwapImage &imgR = itR->second;

        /* Wait for the game/compositor's GPU DMA-BUF write fence to finish BEFORE reading pixels! */
        uint64_t t0 = NowNs();
        if (imgL.dmabufFd >= 0 && imgR.dmabufFd >= 0) {
            struct pollfd pfds[2];
            pfds[0].fd = imgL.dmabufFd; pfds[0].events = POLLIN; pfds[0].revents = 0;
            pfds[1].fd = imgR.dmabufFd; pfds[1].events = POLLIN; pfds[1].revents = 0;
            poll(pfds, 2, 16);
        }
        uint64_t t1 = NowNs();

        uint32_t dstW = (hdr && hdr->eye_width >= 256) ? (uint32_t)hdr->eye_width : imgL.width;
        uint32_t dstH = (hdr && hdr->eye_height >= 256) ? (uint32_t)hdr->eye_height : imgL.height;
        dstW = std::min(dstW, (uint32_t)VD_VR_MAX_EYE_W);
        dstH = std::min(dstH, (uint32_t)VD_VR_MAX_EYE_H);
        if (dstW == 0 || dstH == 0) return false;

        size_t eyeBytes = (size_t)dstW * (size_t)dstH * 4u;
        if (!EnsureBlitLocked(dstW, dstH)) return false;
        if (!EnsureStagingLocked(eyeBytes * 2u)) return false;

        vkResetFences(m_device, 1, &m_fence);
        vkResetCommandBuffer(m_cmdBuf, 0);

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(m_cmdBuf, &bi);

        auto recordEye = [&](const SwapImage &img, const vr::VRTextureBounds_t &b, VkImage blitDst, VkDeviceSize bufOff) {
            /* Source: GENERAL -> TRANSFER_SRC_OPTIMAL; BlitDst: UNDEFINED -> TRANSFER_DST_OPTIMAL */
            VkImageMemoryBarrier pre[2]{};
            pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            pre[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].image = img.image;
            pre[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

            pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[1].srcAccessMask = 0;
            pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].image = blitDst;
            pre[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

            vkCmdPipelineBarrier(m_cmdBuf,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, nullptr, 0, nullptr, 2, pre);

            float u0 = b.uMin, u1 = b.uMax, v0 = b.vMin, v1 = b.vMax;
            if (fabsf(u1 - u0) < 0.01f) { u0 = 0.0f; u1 = 1.0f; }
            if (fabsf(v1 - v0) < 0.01f) { v0 = 0.0f; v1 = 1.0f; }
            int32_t sx0 = std::clamp((int32_t)lroundf(u0 * (float)img.width), 0, (int32_t)img.width);
            int32_t sx1 = std::clamp((int32_t)lroundf(u1 * (float)img.width), 0, (int32_t)img.width);
            int32_t sy0 = std::clamp((int32_t)lroundf(v0 * (float)img.height), 0, (int32_t)img.height);
            int32_t sy1 = std::clamp((int32_t)lroundf(v1 * (float)img.height), 0, (int32_t)img.height);
            if (sx0 == sx1) { sx0 = 0; sx1 = (int32_t)img.width; }
            if (sy0 == sy1) { sy0 = 0; sy1 = (int32_t)img.height; }

            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            blit.srcOffsets[0] = { sx0, sy0, 0 };
            blit.srcOffsets[1] = { sx1, sy1, 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            blit.dstOffsets[0] = { 0, 0, 0 };
            blit.dstOffsets[1] = { (int32_t)dstW, (int32_t)dstH, 1 };
            vkCmdBlitImage(m_cmdBuf,
                img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                blitDst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1, &blit, VK_FILTER_LINEAR);

            /* BlitDst -> TRANSFER_SRC_OPTIMAL; Source -> GENERAL */
            VkImageMemoryBarrier mid[2]{};
            mid[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            mid[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mid[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            mid[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            mid[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            mid[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mid[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mid[0].image = blitDst;
            mid[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

            mid[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            mid[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            mid[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            mid[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            mid[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            mid[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mid[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            mid[1].image = img.image;
            mid[1].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

            vkCmdPipelineBarrier(m_cmdBuf,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                0, 0, nullptr, 0, nullptr, 2, mid);

            VkBufferImageCopy region{};
            region.bufferOffset = bufOff;
            region.bufferRowLength = dstW;
            region.bufferImageHeight = dstH;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { dstW, dstH, 1 };
            vkCmdCopyImageToBuffer(m_cmdBuf, blitDst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   m_stagingBuf, 1, &region);
        };

        recordEye(imgL, boundsL, m_blitImg[0], 0);
        recordEye(imgR, boundsR, m_blitImg[1], eyeBytes);
        vkEndCommandBuffer(m_cmdBuf);

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &m_cmdBuf;
        if (vkQueueSubmit(m_queue, 1, &si, m_fence) != VK_SUCCESS) return false;
        if (vkWaitForFences(m_device, 1, &m_fence, VK_TRUE, 200000000ULL) != VK_SUCCESS) return false;
        uint64_t t2 = NowNs();

        /* Parallel 2-thread copy of Left + Right eyes into /dev/shm */
        uint32_t off0 = (slot & 1u) ? VD_VR_SLOT1_EYE0_OFF : VD_VR_EYE0_OFF;
        uint32_t off1 = (slot & 1u) ? VD_VR_SLOT1_EYE1_OFF : VD_VR_EYE1_OFF;
        const uint8_t *srcBase = (const uint8_t *)m_stagingPtr;
        std::thread copyR([=]() {
            memcpy(shmMem + off1, srcBase + eyeBytes, eyeBytes);
        });
        memcpy(shmMem + off0, srcBase, eyeBytes);
        copyR.join();
        uint64_t t3 = NowNs();

        if (outPollMs)   *outPollMs   = (double)(t1 - t0) / 1e6;
        if (outGpuMs)    *outGpuMs    = (double)(t2 - t1) / 1e6;
        if (outMemcpyMs) *outMemcpyMs = (double)(t3 - t2) / 1e6;

        hdr->submit_w = (int32_t)dstW;
        hdr->submit_h = (int32_t)dstH;
        hdr->submit_stride = (int32_t)(dstW * 4u);
        hdr->submit_format = 0; /* BGRA8 (matches OculusStreamer B8G8R8A8_UNorm_SRgb) */
        hdr->eye_offset[0] = off0;
        hdr->eye_offset[1] = off1;
        return true;
    }

    void SignalSyncTexture(vr::SharedTextureHandle_t syncHandle, vr::IVRIPCResourceManagerClient *ipc)
    {
        if (!syncHandle || !ipc || !m_device || !m_pfnImportSemFd || !m_pfnGetSemCounter || !m_pfnSignalSem) return;
        std::lock_guard<std::mutex> lk(m_lock);
        VkSemaphore sem = VK_NULL_HANDLE;
        auto it = m_syncSems.find(syncHandle);
        if (it != m_syncSems.end()) {
            sem = it->second;
        } else {
            uint64_t ipcHandle = 0;
            int fd = -1;
            if (!ipc->RefResource(syncHandle, &ipcHandle) || !ipc->ReceiveSharedFd(ipcHandle, &fd) || fd < 0) {
                m_syncSems[syncHandle] = VK_NULL_HANDLE;
                return;
            }
            VkSemaphoreTypeCreateInfo st{};
            st.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            st.initialValue = 0;
            VkSemaphoreCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            sci.pNext = &st;
            if (vkCreateSemaphore(m_device, &sci, nullptr, &sem) != VK_SUCCESS) {
                close(fd);
                m_syncSems[syncHandle] = VK_NULL_HANDLE;
                return;
            }
            VkImportSemaphoreFdInfoKHR imp{};
            imp.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
            imp.semaphore = sem;
            imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
            imp.fd = fd;
            if (vkImportSemaphoreFdKHR_call(imp) != VK_SUCCESS) {
                close(fd);
                vkDestroySemaphore(m_device, sem, nullptr);
                sem = VK_NULL_HANDLE;
            }
            m_syncSems[syncHandle] = sem;
            DriverLog("Imported sync timeline semaphore handle=0x%llx -> sem=%p",
                      (unsigned long long)syncHandle, (void *)sem);
        }
        if (sem == VK_NULL_HANDLE) return;

        uint64_t val = 0;
        if (m_pfnGetSemCounter(m_device, sem, &val) == VK_SUCCESS) {
            if (m_syncLogCount < 3) {
                DriverLog("Sync semaphore val=%llu -> signaling %llu",
                          (unsigned long long)val, (unsigned long long)(val + 1));
                m_syncLogCount++;
            }
            if ((val & 1ULL) != 0) {
                VkSemaphoreSignalInfo ssi{};
                ssi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
                ssi.semaphore = sem;
                ssi.value = val + 1;
                m_pfnSignalSem(m_device, &ssi);
            }
        }
    }

private:
    VkResult vkImportSemaphoreFdKHR_call(const VkImportSemaphoreFdInfoKHR &imp)
    {
        return m_pfnImportSemFd(m_device, &imp);
    }

    static void MapFormat(uint32_t reqFmt, VkFormat *outVk, uint32_t *outDrm, int *outIsRgba)
    {
        switch (reqFmt) {
            /* DXGI formats */
            case 28: *outVk = VK_FORMAT_R8G8B8A8_UNORM; *outDrm = kDrmFormatABGR8888; *outIsRgba = 1; return;
            case 29: *outVk = VK_FORMAT_R8G8B8A8_SRGB;  *outDrm = kDrmFormatABGR8888; *outIsRgba = 1; return;
            case 87: *outVk = VK_FORMAT_B8G8R8A8_UNORM; *outDrm = kDrmFormatARGB8888; *outIsRgba = 0; return;
            case 91: *outVk = VK_FORMAT_B8G8R8A8_SRGB;  *outDrm = kDrmFormatARGB8888; *outIsRgba = 0; return;
            /* Vulkan formats */
            case VK_FORMAT_R8G8B8A8_UNORM: *outVk = VK_FORMAT_R8G8B8A8_UNORM; *outDrm = kDrmFormatABGR8888; *outIsRgba = 1; return;
            case VK_FORMAT_R8G8B8A8_SRGB:  *outVk = VK_FORMAT_R8G8B8A8_SRGB;  *outDrm = kDrmFormatABGR8888; *outIsRgba = 1; return;
            case VK_FORMAT_B8G8R8A8_UNORM: *outVk = VK_FORMAT_B8G8R8A8_UNORM; *outDrm = kDrmFormatARGB8888; *outIsRgba = 0; return;
            case VK_FORMAT_B8G8R8A8_SRGB:  *outVk = VK_FORMAT_B8G8R8A8_SRGB;  *outDrm = kDrmFormatARGB8888; *outIsRgba = 0; return;
            default:
                *outVk = VK_FORMAT_R8G8B8A8_SRGB;
                *outDrm = kDrmFormatABGR8888;
                *outIsRgba = 1;
                return;
        }
    }

    [[maybe_unused]] std::vector<uint64_t> SelectModifiers(VkFormat vkFmt, uint32_t drmFmt, vr::IVRIPCResourceManagerClient *ipc)
    {
        /* Query physical device's supported modifiers for this VkFormat */
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps{};
        fmtProps.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps.pNext = &modList;
        vkGetPhysicalDeviceFormatProperties2(m_physDev, vkFmt, &fmtProps);

        std::vector<VkDrmFormatModifierPropertiesEXT> devMods(modList.drmFormatModifierCount);
        if (!devMods.empty()) {
            modList.pDrmFormatModifierProperties = devMods.data();
            vkGetPhysicalDeviceFormatProperties2(m_physDev, vkFmt, &fmtProps);
        }

        /* Query SteamVR's allowed modifiers */
        uint32_t vrModCount = 0;
        std::vector<uint64_t> vrMods;
        if (ipc->GetDmabufModifiers(vr::VRApplication_Scene, drmFmt, &vrModCount, nullptr) && vrModCount > 0) {
            vrMods.resize(vrModCount);
            ipc->GetDmabufModifiers(vr::VRApplication_Scene, drmFmt, &vrModCount, vrMods.data());
        }

        const VkFormatFeatureFlags need =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;

        std::vector<uint64_t> out;
        auto isAllowedByVr = [&](uint64_t m) {
            if (vrMods.empty()) return true;
            for (uint64_t vm : vrMods) {
                if (vm == m || vm == kDrmModInvalid) return true;
            }
            return false;
        };

        /* Prefer LINEAR ONLY if supported by both device & SteamVR so cross-API
         * clients (OpenGL/radeonsi + Vulkan/RADV + Proton) share exact linear layout. */
        for (const auto &dm : devMods) {
            if (dm.drmFormatModifier == kDrmModLinear &&
                (dm.drmFormatModifierTilingFeatures & need) == need &&
                isAllowedByVr(kDrmModLinear)) {
                out.push_back(kDrmModLinear);
                return out;
            }
        }
        /* Also add single-plane modifiers as fallback */
        for (const auto &dm : devMods) {
            if (dm.drmFormatModifier == kDrmModLinear) continue;
            if (dm.drmFormatModifierPlaneCount == 1 &&
                (dm.drmFormatModifierTilingFeatures & need) == need &&
                isAllowedByVr(dm.drmFormatModifier)) {
                out.push_back(dm.drmFormatModifier);
            }
        }
        if (out.empty()) out.push_back(kDrmModLinear);
        return out;
    }

    uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags req)
    {
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(m_physDev, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    bool CreateOneSharedVulkanImage(SwapImage &si, vr::IVRIPCResourceManagerClient *ipc)
    {
        /* Let SteamVR's IPCResourceManager allocate the canonical VK_IMAGE_TILING_OPTIMAL
         * shared Vulkan image so vrcompositor, Proton/DXVK, OpenGL, and native Vulkan games
         * all agree 100% on the exact AMD RADV tiling layout! */
        vr::SharedTextureHandle_t handle = 0;
        bool ok = ipc->NewSharedVulkanImage(
            (uint32_t)si.vkFormat,
            si.width,
            si.height,
            /*bRenderable=*/true,
            /*bMappable=*/false,
            /*bDepthStencil=*/false,
            /*bComputeAccess=*/false,
            /*bMutable=*/true,
            /*unMipLevels=*/1,
            /*unArrayLayerCount=*/1,
            /*unAdditionalVkCreateFlags=*/0,
            /*unAdditionalVkUsageFlags=*/VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            &handle);
        if (!ok || handle == 0) {
            DriverLog("NewSharedVulkanImage failed (%ux%u vkFmt=%d)", si.width, si.height, (int)si.vkFormat);
            return false;
        }

        uint64_t ipcHandle = 0;
        int fd = -1;
        if (!ipc->RefResource(handle, &ipcHandle) || !ipc->ReceiveSharedFd(ipcHandle, &fd) || fd < 0) {
            DriverLog("RefResource/ReceiveSharedFd failed for handle=0x%llx", (unsigned long long)handle);
            ipc->UnrefResource(handle);
            return false;
        }

        /* Keep a dup'ed FD for POLLIN GPU writer-fence synchronization before vkCmdBlitImage */
        int pollFd = dup(fd);

        VkExternalMemoryImageCreateInfo extImg{};
        extImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkImageCreateInfo imgInfo{};
        imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgInfo.pNext = &extImg;
        imgInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.format = si.vkFormat;
        imgInfo.extent = { si.width, si.height, 1 };
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = 1;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vkCreateImage(m_device, &imgInfo, nullptr, &si.image) != VK_SUCCESS) {
            DriverLog("vkCreateImage (OPAQUE_FD OPTIMAL) failed");
            close(fd);
            if (pollFd >= 0) close(pollFd);
            ipc->UnrefResource(handle);
            return false;
        }

        VkMemoryRequirements memReq{};
        vkGetImageMemoryRequirements(m_device, si.image, &memReq);

        VkMemoryDedicatedAllocateInfo dedInfo{};
        dedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedInfo.image = si.image;

        VkImportMemoryFdInfoKHR impInfo{};
        impInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        impInfo.pNext = &dedInfo;
        impInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        impInfo.fd = fd;

        uint32_t memType = FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memType == UINT32_MAX) memType = FindMemoryType(memReq.memoryTypeBits, 0);

        off_t fdSize = lseek(fd, 0, SEEK_END);
        if (fdSize > 0) lseek(fd, 0, SEEK_SET);
        VkDeviceSize allocSize = (fdSize > (off_t)memReq.size) ? (VkDeviceSize)fdSize : memReq.size;

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.pNext = &impInfo;
        allocInfo.allocationSize = allocSize;
        allocInfo.memoryTypeIndex = memType;

        if (vkAllocateMemory(m_device, &allocInfo, nullptr, &si.memory) != VK_SUCCESS) {
            DriverLog("vkAllocateMemory (OPAQUE_FD import) failed (reqSize=%llu fdSize=%lld memType=%u)",
                      (unsigned long long)memReq.size, (long long)fdSize, memType);
            close(fd);
            if (pollFd >= 0) close(pollFd);
            vkDestroyImage(m_device, si.image, nullptr);
            si.image = VK_NULL_HANDLE;
            ipc->UnrefResource(handle);
            return false;
        }
        /* vkAllocateMemory took ownership of fd */
        if (vkBindImageMemory(m_device, si.image, si.memory, 0) != VK_SUCCESS) {
            DriverLog("vkBindImageMemory failed");
            if (pollFd >= 0) close(pollFd);
            vkDestroyImage(m_device, si.image, nullptr);
            vkFreeMemory(m_device, si.memory, nullptr);
            si.image = VK_NULL_HANDLE;
            si.memory = VK_NULL_HANDLE;
            ipc->UnrefResource(handle);
            return false;
        }

        si.handle = handle;
        si.dmabufFd = pollFd;
        static int s_impLog = 0;
        if (s_impLog < 4) {
            DriverLog("Imported NewSharedVulkanImage %ux%u vkFmt=%d OPTIMAL handle=0x%llx memSize=%llu pollFd=%d",
                      si.width, si.height, (int)si.vkFormat,
                      (unsigned long long)handle, (unsigned long long)memReq.size, pollFd);
            s_impLog++;
        }
        return true;
    }

    [[maybe_unused]] bool CreateOneExportedImage(SwapImage &si, uint32_t drmFmt, const std::vector<uint64_t> &mods,
                                vr::IVRIPCResourceManagerClient *ipc)
    {
        VkExternalMemoryImageCreateInfo extImg{};
        extImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkImageDrmFormatModifierListCreateInfoEXT modInfo{};
        modInfo.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
        modInfo.pNext = &extImg;
        modInfo.drmFormatModifierCount = (uint32_t)mods.size();
        modInfo.pDrmFormatModifiers = mods.data();

        VkImageCreateInfo imgInfo{};
        imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imgInfo.pNext = (m_pfnGetDrmModProps != nullptr) ? (void *)&modInfo : (void *)&extImg;
        imgInfo.imageType = VK_IMAGE_TYPE_2D;
        imgInfo.format = si.vkFormat;
        imgInfo.extent = { si.width, si.height, 1 };
        imgInfo.mipLevels = 1;
        imgInfo.arrayLayers = 1;
        imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imgInfo.tiling = (m_pfnGetDrmModProps != nullptr)
            ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR;
        imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vkCreateImage(m_device, &imgInfo, nullptr, &si.image) != VK_SUCCESS) {
            DriverLog("vkCreateImage failed (%ux%u fmt=%d)", si.width, si.height, (int)si.vkFormat);
            return false;
        }

        VkMemoryRequirements memReq{};
        vkGetImageMemoryRequirements(m_device, si.image, &memReq);
        uint32_t memType = FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memType == UINT32_MAX) memType = FindMemoryType(memReq.memoryTypeBits, 0);

        VkMemoryDedicatedAllocateInfo dedInfo{};
        dedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedInfo.image = si.image;

        VkExportMemoryAllocateInfo expInfo{};
        expInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        expInfo.pNext = &dedInfo;
        expInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkMemoryAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocInfo.pNext = &expInfo;
        allocInfo.allocationSize = memReq.size;
        allocInfo.memoryTypeIndex = memType;

        if (vkAllocateMemory(m_device, &allocInfo, nullptr, &si.memory) != VK_SUCCESS) {
            vkDestroyImage(m_device, si.image, nullptr);
            si.image = VK_NULL_HANDLE;
            return false;
        }
        vkBindImageMemory(m_device, si.image, si.memory, 0);

        /* Transition image from UNDEFINED -> GENERAL once before handing to vrcompositor */
        vkResetFences(m_device, 1, &m_fence);
        vkResetCommandBuffer(m_cmdBuf, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(m_cmdBuf, &bi);
        VkImageMemoryBarrier bar{};
        bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.image = si.image;
        bar.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(m_cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &bar);
        vkEndCommandBuffer(m_cmdBuf);
        VkSubmitInfo sub{};
        sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        sub.commandBufferCount = 1;
        sub.pCommandBuffers = &m_cmdBuf;
        vkQueueSubmit(m_queue, 1, &sub, m_fence);
        vkWaitForFences(m_device, 1, &m_fence, VK_TRUE, 200000000ULL);

        /* Export DMA-BUF FD */
        VkMemoryGetFdInfoKHR fdInfo{};
        fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        fdInfo.memory = si.memory;
        fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int dmabufFd = -1;
        if (m_pfnGetMemoryFd(m_device, &fdInfo, &dmabufFd) != VK_SUCCESS || dmabufFd < 0) {
            DriverLog("vkGetMemoryFdKHR failed");
            vkDestroyImage(m_device, si.image, nullptr);
            vkFreeMemory(m_device, si.memory, nullptr);
            si.image = VK_NULL_HANDLE;
            si.memory = VK_NULL_HANDLE;
            return false;
        }

        uint64_t chosenMod = kDrmModLinear;
        if (m_pfnGetDrmModProps) {
            VkImageDrmFormatModifierPropertiesEXT mp{};
            mp.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
            if (m_pfnGetDrmModProps(m_device, si.image, &mp) == VK_SUCCESS) {
                chosenMod = mp.drmFormatModifier;
            }
        }

        VkImageSubresource subres{};
        subres.aspectMask = (m_pfnGetDrmModProps != nullptr)
            ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT : VK_IMAGE_ASPECT_COLOR_BIT;
        subres.mipLevel = 0;
        subres.arrayLayer = 0;
        VkSubresourceLayout layout{};
        vkGetImageSubresourceLayout(m_device, si.image, &subres, &layout);

        vr::DmabufAttributes_t attrs{};
        attrs.pNext = nullptr;
        attrs.unWidth = si.width;
        attrs.unHeight = si.height;
        attrs.unDepth = 1;
        attrs.unMipLevels = 1;
        attrs.unArrayLayers = 1;
        attrs.unSampleCount = 1;
        attrs.unFormat = drmFmt;
        attrs.ulModifier = chosenMod;
        attrs.unPlaneCount = 1;
        attrs.plane[0].unOffset = (uint32_t)layout.offset;
        attrs.plane[0].unStride = (uint32_t)layout.rowPitch;
        attrs.plane[0].nFd = dmabufFd;

        bool imported = ipc->ImportDmabuf(vr::VRApplication_Scene, &attrs, &si.handle);
        if (imported && si.handle != 0) {
            si.dmabufFd = dmabufFd; /* Keep FD open for POLLIN GPU writer-fence sync in Present() */
            static int s_modLog = 0;
            if (s_modLog < 4) {
                DriverLog("Exported DMA-BUF %ux%u fmt=0x%x mod=0x%llx stride=%u offset=%u fd=%d",
                          si.width, si.height, drmFmt, (unsigned long long)chosenMod,
                          (unsigned)layout.rowPitch, (unsigned)layout.offset, dmabufFd);
                s_modLog++;
            }
            return true;
        }
        close(dmabufFd);
        DriverLog("ImportDmabuf failed (fmt=0x%x mod=0x%llx stride=%u)",
                  drmFmt, (unsigned long long)chosenMod, (unsigned)layout.rowPitch);
        vkDestroyImage(m_device, si.image, nullptr);
        vkFreeMemory(m_device, si.memory, nullptr);
        si.image = VK_NULL_HANDLE;
        si.memory = VK_NULL_HANDLE;
        return false;
    }

    void DestroyGroupLocked(int gid, vr::IVRIPCResourceManagerClient *ipc)
    {
        auto git = m_groups.find(gid);
        if (git == m_groups.end()) return;
        if (m_device) vkDeviceWaitIdle(m_device);
        for (int i = 0; i < 3; i++) {
            auto it = m_images.find(git->second.handles[i]);
            if (it != m_images.end()) {
                if (ipc && it->second.handle) ipc->UnrefResource(it->second.handle);
                if (it->second.dmabufFd >= 0) close(it->second.dmabufFd);
                if (it->second.image) vkDestroyImage(m_device, it->second.image, nullptr);
                if (it->second.memory) vkFreeMemory(m_device, it->second.memory, nullptr);
                m_images.erase(it);
            }
        }
        m_groups.erase(git);
    }

    bool EnsureBlitLocked(uint32_t w, uint32_t h)
    {
        if (m_blitW == w && m_blitH == h && m_blitImg[0] != VK_NULL_HANDLE && m_blitImg[1] != VK_NULL_HANDLE) {
            return true;
        }
        DestroyBlitLocked();
        for (int i = 0; i < 2; i++) {
            VkImageCreateInfo ii{};
            ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = VK_FORMAT_B8G8R8A8_SRGB;
            ii.extent = { w, h, 1 };
            ii.mipLevels = 1;
            ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(m_device, &ii, nullptr, &m_blitImg[i]) != VK_SUCCESS) {
                DestroyBlitLocked();
                return false;
            }
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(m_device, m_blitImg[i], &mr);
            uint32_t mt = FindMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt == UINT32_MAX) mt = FindMemoryType(mr.memoryTypeBits, 0);
            VkMemoryAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex = mt;
            if (vkAllocateMemory(m_device, &ai, nullptr, &m_blitMem[i]) != VK_SUCCESS) {
                DestroyBlitLocked();
                return false;
            }
            vkBindImageMemory(m_device, m_blitImg[i], m_blitMem[i], 0);
        }
        m_blitW = w;
        m_blitH = h;
        return true;
    }

    void DestroyBlitLocked()
    {
        for (int i = 0; i < 2; i++) {
            if (m_blitImg[i]) { vkDestroyImage(m_device, m_blitImg[i], nullptr); m_blitImg[i] = VK_NULL_HANDLE; }
            if (m_blitMem[i]) { vkFreeMemory(m_device, m_blitMem[i], nullptr); m_blitMem[i] = VK_NULL_HANDLE; }
        }
        m_blitW = m_blitH = 0;
    }

    bool EnsureStagingLocked(size_t needed)
    {
        if (m_stagingSize >= needed && m_stagingPtr != nullptr) return true;
        DestroyStagingLocked();

        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = needed;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(m_device, &bi, nullptr, &m_stagingBuf) != VK_SUCCESS) return false;

        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(m_device, m_stagingBuf, &mr);
        uint32_t mt = FindMemoryType(mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mt == UINT32_MAX) {
            mt = FindMemoryType(mr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (mt == UINT32_MAX) return false;

        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = mt;
        if (vkAllocateMemory(m_device, &ai, nullptr, &m_stagingMem) != VK_SUCCESS) return false;
        vkBindBufferMemory(m_device, m_stagingBuf, m_stagingMem, 0);
        if (vkMapMemory(m_device, m_stagingMem, 0, needed, 0, &m_stagingPtr) != VK_SUCCESS) return false;
        m_stagingSize = needed;
        return true;
    }

    void DestroyStagingLocked()
    {
        if (m_stagingPtr) { vkUnmapMemory(m_device, m_stagingMem); m_stagingPtr = nullptr; }
        if (m_stagingBuf) { vkDestroyBuffer(m_device, m_stagingBuf, nullptr); m_stagingBuf = VK_NULL_HANDLE; }
        if (m_stagingMem) { vkFreeMemory(m_device, m_stagingMem, nullptr); m_stagingMem = VK_NULL_HANDLE; }
        m_stagingSize = 0;
    }

    std::mutex m_lock;
    VkInstance m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physDev = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0;
    VkCommandPool m_cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer m_cmdBuf = VK_NULL_HANDLE;
    VkFence m_fence = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR m_pfnGetMemoryFd = nullptr;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT m_pfnGetDrmModProps = nullptr;
    PFN_vkImportSemaphoreFdKHR m_pfnImportSemFd = nullptr;
    PFN_vkGetSemaphoreCounterValueKHR m_pfnGetSemCounter = nullptr;
    PFN_vkSignalSemaphoreKHR m_pfnSignalSem = nullptr;
    std::unordered_map<vr::SharedTextureHandle_t, VkSemaphore> m_syncSems;
    int m_syncLogCount = 0;

    VkImage m_blitImg[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkDeviceMemory m_blitMem[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t m_blitW = 0;
    uint32_t m_blitH = 0;

    VkBuffer m_stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory m_stagingMem = VK_NULL_HANDLE;
    void *m_stagingPtr = nullptr;
    size_t m_stagingSize = 0;

    int m_nextGroupId = 0;
    std::unordered_map<vr::SharedTextureHandle_t, SwapImage> m_images;
    std::unordered_map<int, SwapGroup> m_groups;
};

/* ---------------- Left / Right Quest 3 Touch Controller ---------------- */
class VdControllerDevice : public vr::ITrackedDeviceServerDriver {
public:
    VdControllerDevice(int handIndex, VdVrShmHeader *hdr)
        : m_hand(handIndex), m_hdr(hdr) {}
    virtual ~VdControllerDevice() = default;

    vr::EVRInitError Activate(uint32_t unObjectId) override
    {
        m_objId = unObjectId;
        vr::PropertyContainerHandle_t props = vr::VRProperties()->TrackedDeviceToPropertyContainer(m_objId);

        int32_t hmdModel = m_hdr ? m_hdr->hmd_model : 0;
        vr::VRProperties()->SetStringProperty(props, vr::Prop_TrackingSystemName_String, "oculus");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_ManufacturerName_String, "Oculus");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_ModelNumber_String,
            ControllerDisplayName(hmdModel, m_hand));
        vr::VRProperties()->SetStringProperty(props, vr::Prop_SerialNumber_String,
            m_hand == 0 ? "VDLINUX-CTRL-LEFT" : "VDLINUX-CTRL-RIGHT");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_RenderModelName_String,
            ControllerRenderModelName(hmdModel, m_hand));
        vr::VRProperties()->SetStringProperty(props, vr::Prop_RegisteredDeviceType_String,
            m_hand == 0 ? "oculus/VDLINUX-CTRL-LEFT" : "oculus/VDLINUX-CTRL-RIGHT");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_ControllerType_String, "oculus_touch");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_InputProfilePath_String, "{oculus}/input/touch_profile.json");
        vr::VRProperties()->SetInt32Property(props, vr::Prop_ControllerRoleHint_Int32,
            m_hand == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        vr::VRProperties()->SetInt32Property(props, vr::Prop_DeviceClass_Int32, vr::TrackedDeviceClass_Controller);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_WillDriftInYaw_Bool, false);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceIsWireless_Bool, true);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceProvidesBatteryStatus_Bool, true);
        vr::VRProperties()->SetFloatProperty(props, vr::Prop_DeviceBatteryPercentage_Float, 1.0f);

        auto *inp = vr::VRDriverInput();
        if (m_hand == 0) {
            inp->CreateBooleanComponent(props, "/input/x/click", &m_btnPrimaryClick);
            inp->CreateBooleanComponent(props, "/input/x/touch", &m_btnPrimaryTouch);
            inp->CreateBooleanComponent(props, "/input/y/click", &m_btnSecondaryClick);
            inp->CreateBooleanComponent(props, "/input/y/touch", &m_btnSecondaryTouch);
            inp->CreateBooleanComponent(props, "/input/system/click", &m_btnSystemClick);
            inp->CreateBooleanComponent(props, "/input/system/touch", &m_btnSystemTouch);
        } else {
            inp->CreateBooleanComponent(props, "/input/a/click", &m_btnPrimaryClick);
            inp->CreateBooleanComponent(props, "/input/a/touch", &m_btnPrimaryTouch);
            inp->CreateBooleanComponent(props, "/input/b/click", &m_btnSecondaryClick);
            inp->CreateBooleanComponent(props, "/input/b/touch", &m_btnSecondaryTouch);
        }
        inp->CreateScalarComponent(props, "/input/joystick/x", &m_joyX, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
        inp->CreateScalarComponent(props, "/input/joystick/y", &m_joyY, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
        inp->CreateBooleanComponent(props, "/input/joystick/click", &m_joyClick);
        inp->CreateBooleanComponent(props, "/input/joystick/touch", &m_joyTouch);
        inp->CreateScalarComponent(props, "/input/trigger/value", &m_triggerVal, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
        inp->CreateBooleanComponent(props, "/input/trigger/touch", &m_triggerTouch);
        inp->CreateScalarComponent(props, "/input/grip/value", &m_gripVal, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
        inp->CreateBooleanComponent(props, "/input/grip/touch", &m_gripTouch);
        inp->CreateBooleanComponent(props, "/input/thumbrest/touch", &m_thumbRestTouch);
        inp->CreateHapticComponent(props, "/output/haptic", &m_haptic);

        DriverLog("Activated controller hand=%d objId=%u", m_hand, m_objId);
        return vr::VRInitError_None;
    }

    void Deactivate() override { m_objId = vr::k_unTrackedDeviceIndexInvalid; }
    void EnterStandby() override {}
    void *GetComponent(const char *) override { return nullptr; }
    void DebugRequest(const char *, char *pchResponseBuffer, uint32_t unResponseBufferSize) override
    {
        if (unResponseBufferSize > 0) pchResponseBuffer[0] = '\0';
    }

    vr::DriverPose_t GetPose() override
    {
        vr::DriverPose_t pose{};
        pose.poseIsValid = true;
        pose.result = vr::TrackingResult_Running_OK;
        pose.deviceIsConnected = true;
        pose.qWorldFromDriverRotation = { 1, 0, 0, 0 };
        pose.qDriverFromHeadRotation = { 1, 0, 0, 0 };

        if (m_hdr && m_hdr->pose_seq > 0) {
            float qx = 0, qy = 0, qz = 0, qw = 1, px = 0, py = 0, pz = 0;
            uint32_t valid = 0;
            for (int tries = 0; tries < 8; tries++) {
                uint64_t s1 = m_hdr->pose_seq;
                if (s1 & 1ULL) continue;
                __sync_synchronize();
                qx = m_hdr->hand_quat[m_hand][0];
                qy = m_hdr->hand_quat[m_hand][1];
                qz = m_hdr->hand_quat[m_hand][2];
                qw = m_hdr->hand_quat[m_hand][3];
                px = m_hdr->hand_pos[m_hand][0];
                py = m_hdr->hand_pos[m_hand][1];
                pz = m_hdr->hand_pos[m_hand][2];
                valid = m_hdr->hand_valid[m_hand];
                __sync_synchronize();
                if (m_hdr->pose_seq == s1) break;
            }
            float len = sqrtf(qx * qx + qy * qy + qz * qz + qw * qw);
            if (len > 0.001f) {
                vr::HmdQuaternion_t qRaw = { qw / len, qx / len, qy / len, qz / len };
                /* Quest / Oculus SDK sends aim-pitched Touch orientation; SteamVR oculus_touch
                 * body is pitched +39.4 deg around local +X (inverse of openxr_aim -39.4 deg). */
                static const double kHalfRad = 39.4 * 3.14159265358979323846 / 360.0;
                static const vr::HmdQuaternion_t kPitchOff = { cos(kHalfRad), sin(kHalfRad), 0.0, 0.0 };
                pose.qRotation = QuatMul(qRaw, kPitchOff);
            } else {
                pose.qRotation = { 1, 0, 0, 0 };
            }
            float floorY = FloorOffsetMeters(m_hdr);
            pose.vecPosition[0] = px;
            pose.vecPosition[1] = py + floorY;
            pose.vecPosition[2] = pz;
            pose.poseIsValid = (valid != 0) || (len > 0.001f);
        } else {
            pose.qRotation = { 1, 0, 0, 0 };
            pose.vecPosition[0] = (m_hand == 0) ? -0.25 : 0.25;
            pose.vecPosition[1] = 1.1;
            pose.vecPosition[2] = -0.35;
        }
        return pose;
    }

    void PushState()
    {
        if (m_objId == vr::k_unTrackedDeviceIndexInvalid || !m_hdr || !m_btnPrimaryClick) return;

        vr::DriverPose_t pose = GetPose();
        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(m_objId, pose, sizeof(pose));

        int16_t b = m_hdr->ctrl_buttons;
        int16_t t = m_hdr->ctrl_touches;
        auto *inp = vr::VRDriverInput();

        if (m_hand == 0) {
            inp->UpdateBooleanComponent(m_btnPrimaryClick, (b & kBtnX) != 0, 0);
            inp->UpdateBooleanComponent(m_btnPrimaryTouch, (t & kTouchX) != 0, 0);
            inp->UpdateBooleanComponent(m_btnSecondaryClick, (b & kBtnY) != 0, 0);
            inp->UpdateBooleanComponent(m_btnSecondaryTouch, (t & kTouchY) != 0, 0);
            inp->UpdateBooleanComponent(m_btnSystemClick, (b & kBtnEnter) != 0, 0);
            inp->UpdateBooleanComponent(m_btnSystemTouch, (b & kBtnEnter) != 0, 0);
            inp->UpdateBooleanComponent(m_joyClick, (b & kBtnLThumb) != 0, 0);
            inp->UpdateBooleanComponent(m_joyTouch, (t & kTouchLThumb) != 0, 0);
            inp->UpdateScalarComponent(m_joyX, (float)m_hdr->left_thumb_x / 32767.0f, 0);
            inp->UpdateScalarComponent(m_joyY, (float)m_hdr->left_thumb_y / 32767.0f, 0);
            float trig = (float)m_hdr->left_trigger / 255.0f;
            float grip = (float)m_hdr->left_grip / 255.0f;
            inp->UpdateScalarComponent(m_triggerVal, trig, 0);
            inp->UpdateBooleanComponent(m_triggerTouch, ((t & kTouchLTrigger) != 0) || trig > 0.05f, 0);
            inp->UpdateScalarComponent(m_gripVal, grip, 0);
            inp->UpdateBooleanComponent(m_gripTouch, ((b & kBtnLGrip) != 0) || grip > 0.1f, 0);
            inp->UpdateBooleanComponent(m_thumbRestTouch, (t & kTouchLRest) != 0, 0);
        } else {
            inp->UpdateBooleanComponent(m_btnPrimaryClick, (b & kBtnA) != 0, 0);
            inp->UpdateBooleanComponent(m_btnPrimaryTouch, (t & kTouchA) != 0, 0);
            inp->UpdateBooleanComponent(m_btnSecondaryClick, (b & kBtnB) != 0, 0);
            inp->UpdateBooleanComponent(m_btnSecondaryTouch, (t & kTouchB) != 0, 0);
            inp->UpdateBooleanComponent(m_joyClick, (b & kBtnRThumb) != 0, 0);
            inp->UpdateBooleanComponent(m_joyTouch, (t & kTouchRThumb) != 0, 0);
            inp->UpdateScalarComponent(m_joyX, (float)m_hdr->right_thumb_x / 32767.0f, 0);
            inp->UpdateScalarComponent(m_joyY, (float)m_hdr->right_thumb_y / 32767.0f, 0);
            float trig = (float)m_hdr->right_trigger / 255.0f;
            float grip = (float)m_hdr->right_grip / 255.0f;
            inp->UpdateScalarComponent(m_triggerVal, trig, 0);
            inp->UpdateBooleanComponent(m_triggerTouch, ((t & kTouchRTrigger) != 0) || trig > 0.05f, 0);
            inp->UpdateScalarComponent(m_gripVal, grip, 0);
            inp->UpdateBooleanComponent(m_gripTouch, ((b & kBtnRGrip) != 0) || grip > 0.1f, 0);
            inp->UpdateBooleanComponent(m_thumbRestTouch, (t & kTouchRRest) != 0, 0);
        }
    }

    vr::VRInputComponentHandle_t HapticHandle() const { return m_haptic; }
    int HandIndex() const { return m_hand; }

private:
    int m_hand;
    VdVrShmHeader *m_hdr;
    uint32_t m_objId = vr::k_unTrackedDeviceIndexInvalid;

    vr::VRInputComponentHandle_t m_btnPrimaryClick = 0;
    vr::VRInputComponentHandle_t m_btnPrimaryTouch = 0;
    vr::VRInputComponentHandle_t m_btnSecondaryClick = 0;
    vr::VRInputComponentHandle_t m_btnSecondaryTouch = 0;
    vr::VRInputComponentHandle_t m_btnSystemClick = 0;
    vr::VRInputComponentHandle_t m_btnSystemTouch = 0;
    vr::VRInputComponentHandle_t m_joyX = 0;
    vr::VRInputComponentHandle_t m_joyY = 0;
    vr::VRInputComponentHandle_t m_joyClick = 0;
    vr::VRInputComponentHandle_t m_joyTouch = 0;
    vr::VRInputComponentHandle_t m_triggerVal = 0;
    vr::VRInputComponentHandle_t m_triggerTouch = 0;
    vr::VRInputComponentHandle_t m_gripVal = 0;
    vr::VRInputComponentHandle_t m_gripTouch = 0;
    vr::VRInputComponentHandle_t m_thumbRestTouch = 0;
    vr::VRInputComponentHandle_t m_haptic = 0;
};

/* ---------------- Quest 3 HMD + DirectMode Component ---------------- */
class VdHmdDevice : public vr::ITrackedDeviceServerDriver,
                    public vr::IVRDisplayComponent,
                    public vr::IVRDriverDirectModeComponent {
public:
    VdHmdDevice(uint8_t *shmMem, VdVrShmHeader *hdr, VdControllerDevice *leftCtrl, VdControllerDevice *rightCtrl)
        : m_shmMem(shmMem), m_hdr(hdr), m_leftCtrl(leftCtrl), m_rightCtrl(rightCtrl) {}

    virtual ~VdHmdDevice() { StopPoseThread(); }

    vr::EVRInitError Activate(uint32_t unObjectId) override
    {
        m_objId = unObjectId;
        vr::PropertyContainerHandle_t props = vr::VRProperties()->TrackedDeviceToPropertyContainer(m_objId);

        float hz = (m_hdr && m_hdr->refresh_rate > 20.0f) ? m_hdr->refresh_rate : 90.0f;
        float ipd = (m_hdr && m_hdr->ipd > 0.04f && m_hdr->ipd < 0.09f) ? m_hdr->ipd : 0.063f;

        int32_t hmdModel = m_hdr ? m_hdr->hmd_model : 0;
        vr::VRProperties()->SetStringProperty(props, vr::Prop_TrackingSystemName_String, "oculus");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_ModelNumber_String, HmdModelDisplayName(hmdModel));
        vr::VRProperties()->SetStringProperty(props, vr::Prop_SerialNumber_String, "VDLINUX-HMD-001");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_ManufacturerName_String, "Oculus");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_RenderModelName_String, "generic_hmd");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_RegisteredDeviceType_String, "oculus/VDLINUX-HMD-001");
        vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserIpdMeters_Float, ipd);
        vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserHeadToEyeDepthMeters_Float, 0.0f);
        vr::VRProperties()->SetFloatProperty(props, vr::Prop_DisplayFrequency_Float, hz);
        vr::VRProperties()->SetFloatProperty(props, vr::Prop_SecondsFromVsyncToPhotons_Float, 0.005f);
        vr::VRProperties()->SetUint64Property(props, vr::Prop_CurrentUniverseId_Uint64, 2);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_DriverProvidedChaperoneVisibility_Bool, true);
        vr::VRProperties()->SetStringProperty(props, vr::Prop_DriverProvidedChaperoneJson_String,
            "{"
            "\"jsonid\":\"chaperone_info\","
            "\"universes\":[{"
            "\"collision_bounds\":["
            "[[-1.5,0.0,-1.5],[-1.5,2.4,-1.5],[1.5,2.4,-1.5],[1.5,0.0,-1.5]],"
            "[[1.5,0.0,-1.5],[1.5,2.4,-1.5],[1.5,2.4,1.5],[1.5,0.0,1.5]],"
            "[[1.5,0.0,1.5],[1.5,2.4,1.5],[-1.5,2.4,1.5],[-1.5,0.0,1.5]],"
            "[[-1.5,0.0,1.5],[-1.5,2.4,1.5],[-1.5,2.4,-1.5],[-1.5,0.0,-1.5]]"
            "],"
            "\"play_area\":[3.0,3.0],"
            "\"seated\":{\"translation\":[0.0,0.0,0.0],\"yaw\":0.0},"
            "\"standing\":{\"translation\":[0.0,0.0,0.0],\"yaw\":0.0},"
            "\"time\":\"Sun Dec 06 2026 00:00:00\","
            "\"universeID\":\"2\""
            "}],"
            "\"version\":5"
            "}");
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_IsOnDesktop_Bool, false);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_HasDriverDirectModeComponent_Bool, true);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_DriverDirectModeSendsVsyncEvents_Bool, true);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_DisplayDebugMode_Bool, false);
        vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceIsWireless_Bool, true);
        vr::VRProperties()->SetInt32Property(props, vr::Prop_EdidVendorID_Int32, 0x3E74);
        vr::VRProperties()->SetInt32Property(props, vr::Prop_EdidProductID_Int32, 0x0001);
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceOff_String, "{oculus}/icons/quest_headset_off.png");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceSearching_String, "{oculus}/icons/quest_headset_searching.gif");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceSearchingAlert_String, "{oculus}/icons/quest_headset_searching_alert.gif");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceReady_String, "{oculus}/icons/quest_headset_ready.png");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceReadyAlert_String, "{oculus}/icons/quest_headset_ready_alert.png");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceNotReady_String, "{oculus}/icons/quest_headset_error.png");
        vr::VRProperties()->SetStringProperty(props, vr::Prop_NamedIconPathDeviceStandby_String, "{oculus}/icons/quest_headset_standby.png");

        m_vk.Init();
        StartPoseThread();

        uint32_t ew = 0, eh = 0;
        GetRecommendedRenderTargetSize(&ew, &eh);
        DriverLog("Activated HMD objId=%u (model=%d '%s', res=%ux%u @ %.1fHz, ipd=%.4f)",
                  m_objId, hmdModel, HmdModelDisplayName(hmdModel), ew, eh, hz, ipd);
        return vr::VRInitError_None;
    }

    void Deactivate() override
    {
        StopPoseThread();
        m_vk.Shutdown(vr::VRIPCResourceManager());
        m_objId = vr::k_unTrackedDeviceIndexInvalid;
    }

    void EnterStandby() override {}

    void *GetComponent(const char *pchComponentNameAndVersion) override
    {
        if (strcmp(pchComponentNameAndVersion, vr::IVRDisplayComponent_Version) == 0) {
            return static_cast<vr::IVRDisplayComponent *>(this);
        }
        if (strcmp(pchComponentNameAndVersion, vr::IVRDriverDirectModeComponent_Version) == 0) {
            return static_cast<vr::IVRDriverDirectModeComponent *>(this);
        }
        return nullptr;
    }

    void DebugRequest(const char *, char *pchResponseBuffer, uint32_t unResponseBufferSize) override
    {
        if (unResponseBufferSize > 0) pchResponseBuffer[0] = '\0';
    }

    void ReadHmdPoseAtomic(vr::DriverPose_t &pose, int32_t *outFrameIdx, int64_t *outTs)
    {
        pose = vr::DriverPose_t{};
        pose.poseIsValid = true;
        pose.result = vr::TrackingResult_Running_OK;
        pose.deviceIsConnected = true;
        pose.qWorldFromDriverRotation = { 1, 0, 0, 0 };
        pose.qDriverFromHeadRotation = { 1, 0, 0, 0 };
        if (outFrameIdx) *outFrameIdx = -1;
        if (outTs) *outTs = 0;

        if (m_hdr && m_hdr->pose_seq > 0) {
            float qx = 0, qy = 0, qz = 0, qw = 1, px = 0, py = 0, pz = 0;
            int32_t fidx = -1;
            int64_t fts = 0;
            for (int tries = 0; tries < 8; tries++) {
                uint64_t s1 = m_hdr->pose_seq;
                if (s1 & 1ULL) continue;
                __sync_synchronize();
                qx = m_hdr->hmd_quat[0];
                qy = m_hdr->hmd_quat[1];
                qz = m_hdr->hmd_quat[2];
                qw = m_hdr->hmd_quat[3];
                px = m_hdr->hmd_pos[0];
                py = m_hdr->hmd_pos[1];
                pz = m_hdr->hmd_pos[2];
                fidx = m_hdr->frame_index;
                fts = m_hdr->pose_timestamp;
                __sync_synchronize();
                if (m_hdr->pose_seq == s1) break;
            }
            float len = sqrtf(qx * qx + qy * qy + qz * qz + qw * qw);
            if (len > 0.001f) {
                pose.qRotation = { qw / len, qx / len, qy / len, qz / len };
            } else {
                pose.qRotation = { 1, 0, 0, 0 };
            }
            float floorY = FloorOffsetMeters(m_hdr);
            pose.vecPosition[0] = px;
            pose.vecPosition[1] = py + floorY;
            pose.vecPosition[2] = pz;
            if (outFrameIdx) *outFrameIdx = fidx;
            if (outTs) *outTs = fts;
        } else {
            pose.qRotation = { 1, 0, 0, 0 };
            pose.vecPosition[0] = 0.0;
            pose.vecPosition[1] = 1.6;
            pose.vecPosition[2] = 0.0;
        }
    }

    vr::DriverPose_t GetPose() override
    {
        vr::DriverPose_t pose{};
        ReadHmdPoseAtomic(pose, nullptr, nullptr);
        return pose;
    }

    /* ---- IVRDisplayComponent ---- */
    void GetWindowBounds(int32_t *pnX, int32_t *pnY, uint32_t *pnWidth, uint32_t *pnHeight) override
    {
        uint32_t w = 0, h = 0;
        GetRecommendedRenderTargetSize(&w, &h);
        *pnX = 0;
        *pnY = 0;
        *pnWidth = w * 2;
        *pnHeight = h;
    }

    bool IsDisplayOnDesktop() override { return false; }
    bool IsDisplayRealDisplay() override { return false; }

    void GetRecommendedRenderTargetSize(uint32_t *pnWidth, uint32_t *pnHeight) override
    {
        uint32_t w = 1920, h = 1920;
        if (m_hdr && m_hdr->eye_width >= 512 && m_hdr->eye_height >= 512) {
            w = std::min((uint32_t)m_hdr->eye_width, 2048u);
            h = std::min((uint32_t)m_hdr->eye_height, 2208u);
        }
        *pnWidth = w;
        *pnHeight = h;
    }

    void GetEyeOutputViewport(vr::EVREye eEye, uint32_t *pnX, uint32_t *pnY, uint32_t *pnWidth, uint32_t *pnHeight) override
    {
        uint32_t w = 0, h = 0;
        GetRecommendedRenderTargetSize(&w, &h);
        *pnX = (eEye == vr::Eye_Left) ? 0 : w;
        *pnY = 0;
        *pnWidth = w;
        *pnHeight = h;
    }

    void GetProjectionRaw(vr::EVREye eEye, float *pfLeft, float *pfRight, float *pfTop, float *pfBottom) override
    {
        /* Quest 3 typical FOV fallback */
        float up = 1.07f, down = 1.15f, left = 1.35f, right = 1.03f;
        if (eEye == vr::Eye_Right) {
            std::swap(left, right);
        }
        if (m_hdr) {
            const float *f = (eEye == vr::Eye_Left) ? m_hdr->fov_left : m_hdr->fov_right;
            if (f[0] > 0.1f && f[1] > 0.1f && f[2] > 0.1f && f[3] > 0.1f) {
                up = f[0]; down = f[1]; left = f[2]; right = f[3];
            }
        }
        *pfLeft   = -left;
        *pfRight  =  right;
        *pfTop    = -down;
        *pfBottom =  up;
    }

    vr::DistortionCoordinates_t ComputeDistortion(vr::EVREye, float fU, float fV) override
    {
        vr::DistortionCoordinates_t c{};
        c.rfRed[0] = c.rfGreen[0] = c.rfBlue[0] = fU;
        c.rfRed[1] = c.rfGreen[1] = c.rfBlue[1] = fV;
        return c;
    }

    bool ComputeInverseDistortion(vr::HmdVector2_t *pResult, vr::EVREye, uint32_t, float fU, float fV) override
    {
        if (pResult) {
            pResult->v[0] = fU;
            pResult->v[1] = fV;
        }
        return true;
    }

    /* ---- IVRDriverDirectModeComponent ---- */
    void CreateSwapTextureSet(uint32_t unPid, const SwapTextureSetDesc_t *pDesc, SwapTextureSet_t *pOutSet) override
    {
        if (!pDesc || !pOutSet) return;
        memset(pOutSet, 0, sizeof(*pOutSet));
        m_vk.CreateSwapSet(unPid, pDesc, pOutSet, vr::VRIPCResourceManager());
    }

    void DestroySwapTextureSet(vr::SharedTextureHandle_t sharedTextureHandle) override
    {
        m_vk.DestroySwapSet(sharedTextureHandle, vr::VRIPCResourceManager());
    }

    void DestroyAllSwapTextureSets(uint32_t unPid) override
    {
        m_vk.DestroyAllForPid(unPid, vr::VRIPCResourceManager());
    }

    void GetNextSwapTextureSetIndex(vr::SharedTextureHandle_t sharedTextureHandles[2], uint32_t (*pIndices)[2]) override
    {
        if (!pIndices) return;
        m_vk.NextIndices(sharedTextureHandles, pIndices);
    }

    void SubmitLayer(const SubmitLayerPerEye_t (&perEye)[2]) override
    {
        if (m_layerCount == 0) {
            m_pendingLeft = perEye[0].hTexture;
            m_pendingRight = perEye[1].hTexture;
            m_boundsL = perEye[0].bounds;
            m_boundsR = perEye[1].bounds;
            m_layerQuat = Mat34ToQuat(perEye[0].mHmdPose);
            m_layerPredSec = perEye[0].flHmdPosePredictionTimeInSecondsFromNow;
            m_hasLayerQuat = true;
        }
        m_layerCount++;
    }

    void Present(vr::SharedTextureHandle_t syncTexture) override
    {
        if (m_pendingLeft && m_pendingRight && m_shmMem && m_hdr) {
            uint64_t nextSeq = m_hdr->present_seq + 1ULL;
            uint32_t slot = (uint32_t)((nextSeq - 1ULL) & 1ULL);

            /* Ensure WineBridge has finished uploading the previous frame from this same slot
             * (never overwrites in-flight slot pixels or metadata!). */
            if (m_hdr->vr_active && nextSeq >= 3ULL) {
                uint64_t needUploaded = nextSeq - 2ULL;
                for (int i = 0; i < 60 && m_hdr->uploaded_seq < needUploaded; i++) {
                    usleep(250);
                }
            }

            /* Match perEye[0].mHmdPose BEFORE CopyEyesToShm so frame_index reflects render pose */
            int32_t matchedFrame = m_hdr->frame_index;
            int64_t matchedTs = m_hdr->pose_timestamp;
            double bestDot = 0.0;
            if (m_hasLayerQuat) {
                MatchPoseHistory(m_layerQuat, &matchedFrame, &matchedTs, &bestDot);
            }

            double pollMs = 0.0, gpuMs = 0.0, memcpyMs = 0.0;
            if (m_vk.CopyEyesToShm(m_pendingLeft, m_pendingRight, m_boundsL, m_boundsR, slot, m_shmMem, m_hdr,
                                   &pollMs, &gpuMs, &memcpyMs)) {
                m_hdr->slot_frame_index[slot] = matchedFrame;
                m_hdr->slot_pose_timestamp[slot] = matchedTs;
                m_hdr->slot_w[slot] = m_hdr->submit_w;
                m_hdr->slot_h[slot] = m_hdr->submit_h;
                m_hdr->slot_stride[slot] = m_hdr->submit_stride;
                m_hdr->present_frame_index = matchedFrame;
                m_hdr->present_pose_timestamp = matchedTs;
                __sync_synchronize();
                m_hdr->present_seq = nextSeq;
                m_lastPresentSeq = nextSeq;
                m_presentCount++;
                if (m_presentCount <= 3 || (m_presentCount % 300) == 0) {
                    vr::DriverPose_t curP{};
                    ReadHmdPoseAtomic(curP, nullptr, nullptr);
                    double cdot = fabs(m_layerQuat.w * curP.qRotation.w + m_layerQuat.x * curP.qRotation.x +
                                       m_layerQuat.y * curP.qRotation.y + m_layerQuat.z * curP.qRotation.z);
                    if (cdot > 1.0) cdot = 1.0;
                    double angDeg = 2.0 * acos(cdot) * (180.0 / 3.14159265358979323846);
                    DriverLog("Present #%llu (%dx%d poll=%.2fms gpu=%.2fms cp=%.2fms dot=%.5f ang=%.2fdeg pred=%.1fms fDelta=%d layers=%u)",
                              (unsigned long long)m_presentCount,
                              m_hdr->submit_w, m_hdr->submit_h,
                              pollMs, gpuMs, memcpyMs, bestDot, angDeg,
                              m_layerPredSec * 1000.0,
                              m_hdr->frame_index - matchedFrame, m_layerCount);
                }
            }
        }
        if (syncTexture) {
            m_vk.SignalSyncTexture(syncTexture, vr::VRIPCResourceManager());
        }
        m_pendingLeft = 0;
        m_pendingRight = 0;
        m_hasLayerQuat = false;
        m_layerCount = 0;
    }

    void PostPresent(const Throttling_t *pThrottling) override
    {
        (void)pThrottling;
        float hz = (m_hdr && m_hdr->refresh_rate > 20.0f) ? m_hdr->refresh_rate : 90.0f;
        uint64_t intervalNs = (uint64_t)(1000000000.0 / (double)hz);

        /* Strict monotonic 90Hz vsync pacing: NEVER add an extra frame sleep if we're already at/past deadline! */
        uint64_t now = NowNs();
        if (m_nextVsyncNs == 0) {
            m_nextVsyncNs = now + intervalNs;
        } else if (now < m_nextVsyncNs) {
            uint64_t target = m_nextVsyncNs;
            while (true) {
                now = NowNs();
                if (now >= target) break;
                uint64_t rem = target - now;
                if (rem > 1500000ULL) {
                    usleep(500);
                } else if (rem > 300000ULL) {
                    usleep(100);
                } else {
                    usleep(25);
                }
            }
            m_nextVsyncNs = target + intervalNs;
        } else {
            /* Already past target vsync: fire immediately and schedule next vsync 1 interval from now */
            m_nextVsyncNs = now + intervalNs;
        }
        if (vr::VRServerDriverHost()) {
            vr::VRServerDriverHost()->VsyncEvent(0.0);
        }
    }

    void GetFrameTiming(vr::DriverDirectMode_FrameTiming *pFrameTiming) override
    {
        if (pFrameTiming) {
            pFrameTiming->m_nReprojectionFlags = 0;
        }
    }

private:
    void StartPoseThread()
    {
        m_poseRunning = true;
        m_poseThread = std::thread([this]() {
            uint64_t lastSeq = 0;
            while (m_poseRunning) {
                bool updated = false;
                if (m_hdr) {
                    uint64_t curSeq = m_hdr->pose_seq;
                    if ((curSeq & 1ULL) == 0 && curSeq != lastSeq) {
                        lastSeq = curSeq;
                        updated = true;
                    }
                }
                if (updated || m_idleTicks++ >= 11) {
                    m_idleTicks = 0;
                    if (m_objId != vr::k_unTrackedDeviceIndexInvalid && vr::VRServerDriverHost()) {
                        int32_t fidx = -1;
                        int64_t fts = 0;
                        vr::DriverPose_t p{};
                        ReadHmdPoseAtomic(p, &fidx, &fts);
                        if (updated && fidx >= 0) {
                            RecordPoseHistory(fidx, fts, p.qRotation);
                        }
                        vr::VRServerDriverHost()->TrackedDevicePoseUpdated(m_objId, p, sizeof(p));
                    }
                    if (m_leftCtrl) m_leftCtrl->PushState();
                    if (m_rightCtrl) m_rightCtrl->PushState();
                }
                usleep(500);
            }
        });
    }

    void StopPoseThread()
    {
        m_poseRunning = false;
        if (m_poseThread.joinable()) m_poseThread.join();
    }

    uint8_t *m_shmMem;
    VdVrShmHeader *m_hdr;
    VdControllerDevice *m_leftCtrl;
    VdControllerDevice *m_rightCtrl;
    VulkanBridge m_vk;

    uint32_t m_objId = vr::k_unTrackedDeviceIndexInvalid;
    std::atomic<bool> m_poseRunning{ false };
    std::thread m_poseThread;
    uint32_t m_idleTicks = 0;

    struct PoseHistEntry {
        int32_t frameIdx = -1;
        int64_t timestamp = 0;
        vr::HmdQuaternion_t q{ 1, 0, 0, 0 };
    };

    void RecordPoseHistory(int32_t frameIdx, int64_t ts, const vr::HmdQuaternion_t &q)
    {
        std::lock_guard<std::mutex> lk(m_histLock);
        m_poseHist[m_histHead] = { frameIdx, ts, q };
        m_histHead = (m_histHead + 1) & 63;
    }

    void MatchPoseHistory(const vr::HmdQuaternion_t &qLayer, int32_t *outFrame, int64_t *outTs, double *outDot)
    {
        std::lock_guard<std::mutex> lk(m_histLock);
        double best = -1.0;
        int32_t bestF = *outFrame;
        int64_t bestT = *outTs;
        /* Search newest-to-oldest (last 16 poses ~= 178ms) so ties always pick the most recent pose */
        for (int k = 0; k < 16; k++) {
            int idx = (m_histHead - 1 - k) & 63;
            const auto &e = m_poseHist[idx];
            if (e.frameIdx < 0) continue;
            double d = fabs(qLayer.w * e.q.w + qLayer.x * e.q.x + qLayer.y * e.q.y + qLayer.z * e.q.z);
            if (d > best + 1e-7) {
                best = d;
                bestF = e.frameIdx;
                bestT = e.timestamp;
            }
        }
        if (best > 0.99) {
            *outFrame = bestF;
            *outTs = bestT;
        }
        if (outDot) *outDot = best;
    }

    std::mutex m_histLock;
    PoseHistEntry m_poseHist[64];
    int m_histHead = 0;
    vr::HmdQuaternion_t m_layerQuat{ 1, 0, 0, 0 };
    float m_layerPredSec = 0.0f;
    bool m_hasLayerQuat = false;

    vr::SharedTextureHandle_t m_pendingLeft = 0;
    vr::SharedTextureHandle_t m_pendingRight = 0;
    vr::VRTextureBounds_t m_boundsL{ 0.0f, 0.0f, 1.0f, 1.0f };
    vr::VRTextureBounds_t m_boundsR{ 0.0f, 0.0f, 1.0f, 1.0f };
    uint32_t m_layerCount = 0;
    uint64_t m_lastPresentSeq = 0;
    uint64_t m_presentCount = 0;
    uint64_t m_nextVsyncNs = 0;
};

/* ---------------- Server Tracked Device Provider ---------------- */
class VdServerDriverProvider : public vr::IServerTrackedDeviceProvider {
public:
    vr::EVRInitError Init(vr::IVRDriverContext *pDriverContext) override
    {
        VR_INIT_SERVER_DRIVER_CONTEXT(pDriverContext);
        DriverLog("Initializing Virtual Desktop Linux SteamVR driver...");

        m_shmFd = open(VD_VR_SHM_FILE, O_RDWR);
        if (m_shmFd < 0) {
            DriverLog("Cannot open %s (is vdlinux-encoder running?)", VD_VR_SHM_FILE);
            return vr::VRInitError_Driver_Failed;
        }
        void *m = mmap(nullptr, VD_VR_SHM_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED, m_shmFd, 0);
        if (m == MAP_FAILED) {
            DriverLog("mmap %s failed", VD_VR_SHM_FILE);
            close(m_shmFd);
            m_shmFd = -1;
            return vr::VRInitError_Driver_Failed;
        }
        m_shmMem = (uint8_t *)m;
        m_hdr = (VdVrShmHeader *)m;
        if (m_hdr->magic != VD_VR_SHM_MAGIC) {
            DriverLog("Invalid shm magic 0x%08x", m_hdr->magic);
            munmap(m_shmMem, VD_VR_SHM_TOTAL);
            close(m_shmFd);
            m_shmMem = nullptr;
            m_hdr = nullptr;
            m_shmFd = -1;
            return vr::VRInitError_Driver_Failed;
        }

        /* Request VR session on Virtual Desktop Streamer and wait briefly for geometry */
        m_hdr->haptic_amp[0] = 0.0f;
        m_hdr->haptic_amp[1] = 0.0f;
        m_hdr->vr_requested = 1;
        for (int i = 0; i < 300 && !m_hdr->vr_active; i++) {
            usleep(10000);
        }
        DriverLog("VR shm ready: active=%u eye=%dx%d hz=%.1f ipd=%.4f",
                  m_hdr->vr_active, m_hdr->eye_width, m_hdr->eye_height,
                  m_hdr->refresh_rate, m_hdr->ipd);

        m_leftCtrl  = new VdControllerDevice(0, m_hdr);
        m_rightCtrl = new VdControllerDevice(1, m_hdr);
        m_hmd       = new VdHmdDevice(m_shmMem, m_hdr, m_leftCtrl, m_rightCtrl);

        vr::VRServerDriverHost()->TrackedDeviceAdded("VDLINUX-HMD-001", vr::TrackedDeviceClass_HMD, m_hmd);
        vr::VRServerDriverHost()->TrackedDeviceAdded("VDLINUX-CTRL-LEFT", vr::TrackedDeviceClass_Controller, m_leftCtrl);
        vr::VRServerDriverHost()->TrackedDeviceAdded("VDLINUX-CTRL-RIGHT", vr::TrackedDeviceClass_Controller, m_rightCtrl);
        return vr::VRInitError_None;
    }

    void Cleanup() override
    {
        DriverLog("Cleaning up Virtual Desktop Linux SteamVR driver...");
        if (m_hdr) {
            m_hdr->vr_requested = 0;
        }
        delete m_hmd;       m_hmd = nullptr;
        delete m_leftCtrl;  m_leftCtrl = nullptr;
        delete m_rightCtrl; m_rightCtrl = nullptr;
        if (m_shmMem) {
            munmap(m_shmMem, VD_VR_SHM_TOTAL);
            m_shmMem = nullptr;
            m_hdr = nullptr;
        }
        if (m_shmFd >= 0) {
            close(m_shmFd);
            m_shmFd = -1;
        }
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char *const *GetInterfaceVersions() override { return vr::k_InterfaceVersions; }

    void RunFrame() override
    {
        uint64_t now = NowNs();
        vr::VREvent_t ev;
        while (vr::VRServerDriverHost() && vr::VRServerDriverHost()->PollNextEvent(&ev, sizeof(ev))) {
            if (ev.eventType == vr::VREvent_Input_HapticVibration && m_hdr) {
                auto h = ev.data.hapticVibration.componentHandle;
                float amp = std::clamp(ev.data.hapticVibration.fAmplitude, 0.0f, 1.0f);
                float dur = std::clamp(ev.data.hapticVibration.fDurationSeconds, 0.005f, 0.5f);
                uint64_t endNs = now + (uint64_t)(dur * 1e9);
                if (m_leftCtrl && h == m_leftCtrl->HapticHandle()) {
                    m_hdr->haptic_amp[0] = amp;
                    m_hapticEndNs[0] = endNs;
                } else if (m_rightCtrl && h == m_rightCtrl->HapticHandle()) {
                    m_hdr->haptic_amp[1] = amp;
                    m_hapticEndNs[1] = endNs;
                }
            }
        }
        if (m_hdr) {
            for (int i = 0; i < 2; i++) {
                if (m_hapticEndNs[i] != 0 && now >= m_hapticEndNs[i]) {
                    m_hdr->haptic_amp[i] = 0.0f;
                    m_hapticEndNs[i] = 0;
                }
            }
        }
    }

    bool ShouldBlockStandbyMode() override { return true; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

private:
    int m_shmFd = -1;
    uint8_t *m_shmMem = nullptr;
    VdVrShmHeader *m_hdr = nullptr;
    VdHmdDevice *m_hmd = nullptr;
    VdControllerDevice *m_leftCtrl = nullptr;
    VdControllerDevice *m_rightCtrl = nullptr;
    uint64_t m_hapticEndNs[2] = { 0, 0 };
};

static VdServerDriverProvider g_serverDriver;

} // namespace

extern "C" __attribute__((visibility("default")))
void *HmdDriverFactory(const char *pInterfaceName, int *pReturnCode)
{
    if (strcmp(vr::IServerTrackedDeviceProvider_Version, pInterfaceName) == 0) {
        return &g_serverDriver;
    }
    if (pReturnCode) {
        *pReturnCode = vr::VRInitError_Init_InterfaceNotFound;
    }
    return nullptr;
}
