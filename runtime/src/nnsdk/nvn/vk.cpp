#include "nnsdk/nvn/vk.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <mutex>
#include <vector>

#include "nnsdk/nvn/driver.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/ini.h"

namespace nvn {

const char* vk_result_name(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
        case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
        case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        case VK_ERROR_FRAGMENTATION: return "VK_ERROR_FRAGMENTATION";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_NOT_READY: return "VK_NOT_READY";
        default: return "VkResult desconocido";
    }
}

namespace {

// DEPURACIÓN (NIER_SONDA_MEMORIA): cuántas imágenes y cuántas reservas aguanta el driver antes de fallar.
// Las imágenes van todas en una misma reserva, como con gpu_memory.cpp.
void probe_limits(VkContext& c) {
    uint32_t type = 0;
    for (uint32_t k = 0; k < c.memory.memoryTypeCount; k++)
        if (c.memory.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            type = k;
            break;
        }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = 256ull << 20;
    ai.memoryTypeIndex = type;
    VkDeviceMemory block = VK_NULL_HANDLE;
    vkAllocateMemory(c.device, &ai, nullptr, &block);
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    VkDeviceSize offset = 0;
    const char* fail = "ninguno";
    for (int n = 0; n < 6000 && block; n++) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {64, 64, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImage img;
        if (vkCreateImage(c.device, &ii, nullptr, &img) != VK_SUCCESS) { fail = "vkCreateImage"; break; }
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(c.device, img, &req);
        offset = (offset + req.alignment - 1) / req.alignment * req.alignment;
        if (offset + req.size > ai.allocationSize || vkBindImageMemory(c.device, img, block, offset) != VK_SUCCESS) {
            vkDestroyImage(c.device, img, nullptr);
            fail = "sin sitio o vkBindImageMemory";
            break;
        }
        offset += req.size;
        images.push_back(img);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        if (vkCreateImageView(c.device, &vi, nullptr, &view) != VK_SUCCESS) { fail = "vkCreateImageView"; break; }
        views.push_back(view);
    }
    NVN_LOG("sonda: %zu imágenes con vista en una reserva (falla: %s)\n", images.size(), fail);
    for (VkImageView v : views) vkDestroyImageView(c.device, v, nullptr);
    for (VkImage i : images) vkDestroyImage(c.device, i, nullptr);
    if (block) vkFreeMemory(c.device, block, nullptr);
    std::vector<VkDeviceMemory> mems;
    ai.allocationSize = 64 * 1024;
    for (int n = 0; n < 6000; n++) {
        VkDeviceMemory m;
        if (vkAllocateMemory(c.device, &ai, nullptr, &m) != VK_SUCCESS) break;
        mems.push_back(m);
    }
    NVN_LOG("sonda: %zu reservas de 64 KB\n", mems.size());
    for (VkDeviceMemory m : mems) vkFreeMemory(c.device, m, nullptr);
}

// Driver environment: <datos>/driver_env.txt, one NAME=value per line (# starts a comment), set before the driver
// is loaded. Mesa's drivers read their debug settings from the environment when the Vulkan instance is created:
// TU_DEBUG=sysmem,nolrz,noubwc and FD_DEV_FEATURES=… for Turnip (still being brought up on the Adreno 8xx),
// PAN_DEBUG / PANVK_DEBUG for PanVK. The settings menu writes it (Debug → Driver environment). Read at start-up.
void driver_environment() {
    // "env.NAME = value" lines of mhr.ini (Debug → Driver environment), set before the driver loads.
    for (const auto& [key, value] : nnsdk::ini::read()) {
        if (key.compare(0, 4, "env.") != 0 || key.size() == 4) continue;
        setenv(key.c_str() + 4, value.c_str(), 1);
        NVN_LOG("driver environment: %s=%s\n", key.c_str() + 4, value.c_str());
    }
}

bool create(VkContext& c, bool system_driver) {
    driver_environment();
    if (!driver::load(system_driver)) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "MH Rise port";
    app.apiVersion = VK_API_VERSION_1_1;
    std::vector<const char*> instance_ext = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    uint32_t available_count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &available_count, nullptr);
    std::vector<VkExtensionProperties> available(available_count);
    vkEnumerateInstanceExtensionProperties(nullptr, &available_count, available.data());
    auto supports = [](const auto& extensions, const char* name) {
        for (const auto& e : extensions) if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    const bool surface_maintenance = supports(available, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) &&
                                     supports(available, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (surface_maintenance) {
        instance_ext.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        instance_ext.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    }
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(instance_ext.size());
    ici.ppEnabledExtensionNames = instance_ext.data();
    if (VkResult r = vkCreateInstance(&ici, nullptr, &c.instance); r != VK_SUCCESS) {
        NVN_LOG("vkCreateInstance: %s\n", vk_result_name(r));
        return false;
    }
    driver::load_instance(c.instance);

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(c.instance, &count, nullptr);
    if (!count) {
        NVN_LOG("no hay GPU Vulkan\n");
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(c.instance, &count, gpus.data());
    c.gpu = gpus[0];
    vkGetPhysicalDeviceProperties(c.gpu, &c.props);
    {
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &c.subgroup;
        vkGetPhysicalDeviceProperties2(c.gpu, &p2);
        NVN_LOG("subgrupos: tamaño %u, etapas 0x%x, operaciones 0x%x\n", c.subgroup.subgroupSize,
                c.subgroup.supportedStages, c.subgroup.supportedOperations);
    }
    vkGetPhysicalDeviceMemoryProperties(c.gpu, &c.memory);
    NVN_LOG("GPU: %s, Vulkan %u.%u.%u, driver 0x%x\n", c.props.deviceName, VK_VERSION_MAJOR(c.props.apiVersion),
            VK_VERSION_MINOR(c.props.apiVersion), VK_VERSION_PATCH(c.props.apiVersion), c.props.driverVersion);

    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(c.gpu, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> exts(ext_count);
    vkEnumerateDeviceExtensionProperties(c.gpu, nullptr, &ext_count, exts.data());
    for (const char* wanted : {"VK_EXT_external_memory_host", "VK_EXT_vertex_attribute_divisor",
                               "VK_EXT_custom_border_color", "VK_EXT_descriptor_indexing", "VK_EXT_sampler_filter_minmax",
                               "VK_EXT_index_type_uint8",
                               "VK_EXT_extended_dynamic_state", "VK_KHR_imageless_framebuffer",
                               "VK_EXT_depth_clip_enable", "VK_KHR_dynamic_rendering",
                               VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME}) {
        bool found = false;
        for (const VkExtensionProperties& e : exts) found |= strcmp(e.extensionName, wanted) == 0;
        NVN_LOG("extensión %s: %s\n", wanted, found ? "sí" : "no");
    }

    vkGetPhysicalDeviceQueueFamilyProperties(c.gpu, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(c.gpu, &count, families.data());
    c.queue_family = UINT32_MAX;
    for (uint32_t k = 0; k < count && c.queue_family == UINT32_MAX; k++)
        if (families[k].queueFlags & VK_QUEUE_GRAPHICS_BIT && families[k].queueFlags & VK_QUEUE_COMPUTE_BIT)
            c.queue_family = k;
    if (c.queue_family == UINT32_MAX) {
        NVN_LOG("no hay cola gráfica\n");
        return false;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = c.queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    std::vector<const char*> device_ext = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    bool draw_indirect_count = false;
    // Opcionales: STORE_OP_NONE (Qualcomm) para no guardar los adjuntos que un pase no escribe (ver el ejecutor).
    for (const VkExtensionProperties& e : exts)
        if (strcmp(e.extensionName, VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME) == 0 ||
            strcmp(e.extensionName, VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME) == 0 ||
            strcmp(e.extensionName, "VK_KHR_load_store_op_none") == 0) {
            device_ext.push_back(e.extensionName);
            c.store_op_none = true;
            if (strcmp(e.extensionName, VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME) != 0) c.load_op_none = true;
        } else if (strcmp(e.extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
            c.display_timing = true;
        } else if (strcmp(e.extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            c.push_descriptor = true;
        } else if (strcmp(e.extensionName, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
            c.image_format_list = true;
        } else if (strcmp(e.extensionName, VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME) == 0) {
            device_ext.push_back(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME);
            draw_indirect_count = true;
        }
    // Some A8xx Turnip builds report the stock device name. Distinguish the
    // driver by ID so the workaround stays local to Turnip on Adreno 840.
    bool turnip_840 = false;
    if (c.props.vendorID == 0x5143 && strstr(c.props.deviceName, "Adreno (TM) 840")) {
        VkPhysicalDeviceDriverProperties properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &properties};
        vkGetPhysicalDeviceProperties2(c.gpu, &p2);
        turnip_840 = properties.driverID == VK_DRIVER_ID_MESA_TURNIP ||
                     (!properties.driverID && strstr(c.props.deviceName, "Turnip"));
    }
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(c.gpu, &features);
    c.depth_bias_clamp = features.depthBiasClamp == VK_TRUE;
    c.multi_viewport = features.multiViewport == VK_TRUE;
    c.multi_draw_indirect = features.multiDrawIndirect == VK_TRUE;
    c.tessellation = features.tessellationShader == VK_TRUE;
    c.fill_non_solid = features.fillModeNonSolid == VK_TRUE;
    // Guard shader buffer reads on devices with observed GPU translation
    // faults. Index fetches additionally need robustBufferAccess2 below.
    const bool arm = c.props.vendorID == 0x13B5;
    const bool requested = nnsdk::ini::on("robusto") || ((arm || turnip_840) && !nnsdk::ini::on("no_robust"));
    const bool robust = requested && features.robustBufferAccess;
    features.robustBufferAccess = robust;
    if (robust)
        NVN_LOG("robustBufferAccess: on (%s)\n", arm ? "Mali" : turnip_840 ? "Turnip Adreno 840" : "robusto");
    else if (requested)
        NVN_LOG("robustBufferAccess: unavailable\n");
    NVN_LOG("límites: salidas de vértice %u, entradas de fragmento %u, geometry entradas %u salidas %u vértices %u\n",
            c.props.limits.maxVertexOutputComponents, c.props.limits.maxFragmentInputComponents,
            c.props.limits.maxGeometryInputComponents, c.props.limits.maxGeometryOutputComponents,
            c.props.limits.maxGeometryOutputVertices);
    NVN_LOG("memoria: máx. %u reservas, granularidad buffer/imagen %llu\n", c.props.limits.maxMemoryAllocationCount,
            static_cast<unsigned long long>(c.props.limits.bufferImageGranularity));
    for (uint32_t k = 0; k < c.memory.memoryHeapCount; k++)
        NVN_LOG("memoria: heap %u de %llu MB, flags 0x%x\n", k, static_cast<unsigned long long>(c.memory.memoryHeaps[k].size >> 20),
                c.memory.memoryHeaps[k].flags);
    NVN_LOG("features: ASTC %d, BC %d, ETC2 %d, geometry %d, tess %d, anisotropía %d, escrituras en vértice %d y fragmento %d\n",
            features.textureCompressionASTC_LDR, features.textureCompressionBC, features.textureCompressionETC2,
            features.geometryShader, features.tessellationShader, features.samplerAnisotropy,
            features.vertexPipelineStoresAndAtomics, features.fragmentStoresAndAtomics);
    // For the settings menu (SettingsMenu: GpuInfo), which shows the options of this GPU only
    if (FILE* g = fopen((nnsdk::ini::data_dir() + "/gpu.txt").c_str(), "w")) {
        auto has_ext = [&](const char* name) {
            for (const VkExtensionProperties& e : exts)
                if (strcmp(e.extensionName, name) == 0) return 1;
            return 0;
        };
        fprintf(g, "vendor 0x%x\nbc %d\nastc %d\nname %s\neds %d\nvids %d\n", c.props.vendorID,
                features.textureCompressionBC ? 1 : 0, features.textureCompressionASTC_LDR ? 1 : 0, c.props.deviceName,
                has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME), has_ext(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME));
        fclose(g);
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &features;
    // shaderFloat16 (solo eso de VK_KHR_shader_float16_int8): lo piden los shaders FP16 de LSFG (lsfg/); sin él,
    // LSFG usa los FP32. El resto del dispositivo no cambia.
    VkPhysicalDeviceShaderFloat16Int8FeaturesKHR float16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR};
    for (const VkExtensionProperties& e : exts)
        if (strcmp(e.extensionName, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) == 0) {
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            f2.pNext = &float16;
            vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        }
    if (float16.shaderFloat16) {
        float16.shaderInt8 = VK_FALSE;
        dci.pNext = &float16;
        device_ext.push_back(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
    }
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    if (surface_maintenance && supports(exts, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &maintenance;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        if (maintenance.swapchainMaintenance1) {
            maintenance.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &maintenance;
            device_ext.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
            c.present_fences = true;
        }
    }
    // Enable bounded index fetches when supported.
    VkPhysicalDeviceRobustness2FeaturesEXT robust2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    if (robust)
        for (const VkExtensionProperties& e : exts)
            if (strcmp(e.extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) == 0) {
                VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                f2.pNext = &robust2;
                vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
                robust2.nullDescriptor = VK_FALSE;
                robust2.robustImageAccess2 = VK_FALSE;
                if (robust2.robustBufferAccess2) {
                    robust2.pNext = const_cast<void*>(dci.pNext);
                    dci.pNext = &robust2;
                    device_ext.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
                    NVN_LOG("robustBufferAccess2: sí\n");
                }
            }
    if (robust && !robust2.robustBufferAccess2)
        NVN_LOG("robustBufferAccess2: unavailable, index fetches are unprotected\n");
    // Extended dynamic state: the rasterizer and depth/stencil state the game changes most often, set per draw. A game
    // state that differs only in those (cull mode, which face is front, depth test/write/compare, the stencil test and
    // its ops) shares one pipeline instead of one each: fewer pipelines to build (the hitches when something new shows
    // up) and fewer to switch between. Off by default (drivers have had bugs with it): <datos>/dynamic_state at start-up
    // (Settings → Graphics, where the driver has it).
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    if (nnsdk::ini::on("dynamic_state"))
        for (const VkExtensionProperties& e : exts)
            if (strcmp(e.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) == 0) {
                VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                f2.pNext = &eds;
                vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
                if (eds.extendedDynamicState) {
                    eds.pNext = const_cast<void*>(dci.pNext);
                    dci.pNext = &eds;
                    device_ext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
                    c.extended_dynamic_state = true;
                }
            }
    NVN_LOG("extended dynamic state: %s\n", c.extended_dynamic_state ? "on" : "off");
    // Vertex input dynamic state: the attributes' formats and the streams' strides and step rates per draw as well, so
    // a mesh with another vertex layout doesn't make a pipeline of its own. Off by default: <datos>/vertex_input_state at
    // start-up (Settings → Graphics, where the driver has it).
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    if (nnsdk::ini::on("vertex_input_state"))
        for (const VkExtensionProperties& e : exts)
            if (strcmp(e.extensionName, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) == 0) {
                VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                f2.pNext = &vids;
                vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
                if (vids.vertexInputDynamicState) {
                    vids.pNext = const_cast<void*>(dci.pNext);
                    dci.pNext = &vids;
                    device_ext.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
                    c.vertex_input_dynamic_state = true;
                }
            }
    NVN_LOG("vertex input dynamic state: %s\n", c.vertex_input_dynamic_state ? "on" : "off");
    // gl_DrawID, gl_BaseVertex y gl_BaseInstance en los shaders traducidos (el DrawID de los multi-draw).
    VkPhysicalDeviceShaderDrawParametersFeatures draw_parameters{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
    {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &draw_parameters;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        draw_parameters.pNext = const_cast<void*>(dci.pNext);
        if (draw_parameters.shaderDrawParameters) dci.pNext = &draw_parameters;
    }
    NVN_LOG("shaderDrawParameters: %s, draw_indirect_count: %s\n", draw_parameters.shaderDrawParameters ? "sí" : "no",
            draw_indirect_count ? "sí" : "no");
    // Punteros variables a storage buffers (los bucles CAS de Eden que sí se llaman: un puntero como parámetro). Antes no
    // se activaban y los shaders que declaran la capacidad no eran válidos; el driver de Qualcomm los rechazaba.
    VkPhysicalDeviceVariablePointersFeatures variable_pointers{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES};
    {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &variable_pointers;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        variable_pointers.pNext = const_cast<void*>(dci.pNext);
        if (variable_pointers.variablePointersStorageBuffer) dci.pNext = &variable_pointers;
        NVN_LOG("variablePointersStorageBuffer: %s\n", variable_pointers.variablePointersStorageBuffer ? "yes" : "no");
    }
    // Bindless (arrays de texturas con índice por píxel), bordes exactos y reducción MIN/MAX: solo lo que se usa.
    auto has_ext = [&](const char* name) {
        for (const VkExtensionProperties& e : exts)
            if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT indexing_query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
    VkPhysicalDeviceDescriptorIndexingFeaturesEXT indexing{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES_EXT};
    if (has_ext(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &indexing_query;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        NVN_LOG("descriptor_indexing: no uniforme (texturas) %d, runtimeDescriptorArray %d, partiallyBound %d, "
                "updateAfterBind (texturas) %d, variableDescriptorCount %d\n",
                indexing_query.shaderSampledImageArrayNonUniformIndexing, indexing_query.runtimeDescriptorArray,
                indexing_query.descriptorBindingPartiallyBound, indexing_query.descriptorBindingSampledImageUpdateAfterBind,
                indexing_query.descriptorBindingVariableDescriptorCount);
        if (indexing_query.shaderSampledImageArrayNonUniformIndexing) {
            indexing.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            indexing.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &indexing;
            device_ext.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
            c.nonuniform_sampled = true;
        }
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (has_ext(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &border;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        VkPhysicalDeviceCustomBorderColorPropertiesEXT border_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &border_props;
        vkGetPhysicalDeviceProperties2(c.gpu, &p2);
        NVN_LOG("custom_border_color: %d, sin formato %d, hasta %u samplers\n", border.customBorderColors,
                border.customBorderColorWithoutFormat, border_props.maxCustomBorderColorSamplers);
        if (border.customBorderColors && border.customBorderColorWithoutFormat) {
            border.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &border;
            device_ext.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
            c.custom_border_color = true;
            c.max_custom_border_samplers = border_props.maxCustomBorderColorSamplers;
        }
    }
    if (has_ext(VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME)) {
        device_ext.push_back(VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME);
        c.filter_minmax = true;
    }
    bool ext_mem_fd = false, ext_dma_buf = false;
    if (has_ext(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) && has_ext(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        device_ext.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        device_ext.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        ext_mem_fd = ext_dma_buf = true;
    }
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    VkPhysicalDeviceFaultFeaturesEXT fault_features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    bool want_device_fault = false;
    if (!nnsdk::ini::on("no_device_fault") && has_ext(VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &fault_features;
        vkGetPhysicalDeviceFeatures2(c.gpu, &f2);
        if (fault_features.deviceFault) {
            fault_features.pNext = const_cast<void*>(dci.pNext);
            dci.pNext = &fault_features;
            device_ext.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
            want_device_fault = true;
        }
    }
#endif
    NVN_LOG("shaderFloat16: %s\n", float16.shaderFloat16 ? "sí" : "no");
    dci.enabledExtensionCount = static_cast<uint32_t>(device_ext.size());
    dci.ppEnabledExtensionNames = device_ext.data();
    VkResult r = vkCreateDevice(c.gpu, &dci, nullptr, &c.device);
    if (r != VK_SUCCESS && device_ext.size() > 1) {  // sin las opcionales, antes que no arrancar
        NVN_LOG("vkCreateDevice con extensiones opcionales: %s; sin ellas\n", vk_result_name(r));
        c.store_op_none = c.load_op_none = c.display_timing = c.push_descriptor = c.present_fences = false;
        c.vertex_input_dynamic_state = c.extended_dynamic_state = false;
        c.nonuniform_sampled = c.custom_border_color = c.filter_minmax = false;
        c.device_fault = c.device_fault_vendor_binary = false;
        ext_mem_fd = ext_dma_buf = false;
        float16.shaderFloat16 = VK_FALSE;
        draw_indirect_count = false;
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
        want_device_fault = false;
        fault_features.deviceFault = VK_FALSE;
        fault_features.deviceFaultVendorBinary = VK_FALSE;
#endif
        dci.pNext = nullptr;
        dci.enabledExtensionCount = 1;
        r = vkCreateDevice(c.gpu, &dci, nullptr, &c.device);
    }
    if (r != VK_SUCCESS) {
        NVN_LOG("vkCreateDevice: %s\n", vk_result_name(r));
        return false;
    }
    vkGetDeviceQueue(c.device, c.queue_family, 0, &c.queue);
    driver::check();
    c.shader_float16 = float16.shaderFloat16;
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    if (want_device_fault) {
        c.get_device_fault_info =
            reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(vkGetDeviceProcAddr(c.device, "vkGetDeviceFaultInfoEXT"));
        c.device_fault = c.get_device_fault_info != nullptr;
        c.device_fault_vendor_binary = c.device_fault && fault_features.deviceFaultVendorBinary == VK_TRUE;
    }
    NVN_LOG("extensión VK_EXT_device_fault: %s (vendor_binary=%d)\n", c.device_fault ? "sí" : "no",
            c.device_fault_vendor_binary ? 1 : 0);
#endif
    if (draw_indirect_count) {
        c.draw_indexed_indirect_count = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCountKHR>(
            vkGetDeviceProcAddr(c.device, "vkCmdDrawIndexedIndirectCountKHR"));
        c.draw_indirect_count = reinterpret_cast<PFN_vkCmdDrawIndirectCountKHR>(vkGetDeviceProcAddr(c.device, "vkCmdDrawIndirectCountKHR"));
    }
    if (ext_mem_fd && ext_dma_buf && !nnsdk::ini::on("no_uma")) {
        c.get_memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(c.device, "vkGetMemoryFdKHR"));
        constexpr VkBufferUsageFlags kUmaUsage =
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkPhysicalDeviceExternalBufferInfo ebi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        ebi.usage = kUmaUsage;
        ebi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkExternalBufferProperties ebp{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(c.gpu, &ebi, &ebp);
        if (c.get_memory_fd &&
            (ebp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
            VkExternalMemoryBufferCreateInfo embi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
            embi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &embi};
            bci.size = 4096;
            bci.usage = kUmaUsage;
            VkBuffer test_buf = VK_NULL_HANDLE;
            if (vkCreateBuffer(c.device, &bci, nullptr, &test_buf) == VK_SUCCESS) {
                VkMemoryRequirements req{};
                vkGetBufferMemoryRequirements(c.device, test_buf, &req);
                constexpr VkMemoryPropertyFlags kMust =
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
                uint32_t chosen = UINT32_MAX;
                for (uint32_t i = 0; i < c.memory.memoryTypeCount; ++i) {
                    if (!(req.memoryTypeBits & (1u << i))) continue;
                    const VkMemoryPropertyFlags f = c.memory.memoryTypes[i].propertyFlags;
                    if ((f & (kMust | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) == (kMust | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                        chosen = i;
                        break;
                    }
                    if (chosen == UINT32_MAX && (f & kMust) == kMust) chosen = i;
                }
                if (chosen != UINT32_MAX) {
                    VkExportMemoryAllocateInfo emai{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
                    emai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &emai};
                    mai.allocationSize = req.size;
                    mai.memoryTypeIndex = chosen;
                    VkDeviceMemory test_mem = VK_NULL_HANDLE;
                    if (vkAllocateMemory(c.device, &mai, nullptr, &test_mem) == VK_SUCCESS) {
                        VkMemoryGetFdInfoKHR fdi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
                        fdi.memory = test_mem;
                        fdi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                        int fd = -1;
                        if (vkBindBufferMemory(c.device, test_buf, test_mem, 0) == VK_SUCCESS &&
                            c.get_memory_fd(c.device, &fdi, &fd) == VK_SUCCESS && fd >= 0) {
                            void* m = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                            if (m != MAP_FAILED) {
                                munmap(m, 4096);
                                c.uma_dma_buf = true;
                                c.uma_memory_type = chosen;
                            }
                            close(fd);
                        }
                        vkFreeMemory(c.device, test_mem, nullptr);
                    }
                }
                vkDestroyBuffer(c.device, test_buf, nullptr);
            }
        }
        NVN_LOG("UMA DMA-BUF: %s (tipo %u, flags 0x%x)\n", c.uma_dma_buf ? "activo" : "no disponible",
                c.uma_memory_type,
                c.uma_memory_type < c.memory.memoryTypeCount ? c.memory.memoryTypes[c.uma_memory_type].propertyFlags : 0u);
    }
    if (const char* probe = getenv("NIER_SONDA_MEMORIA"); probe && *probe) probe_limits(c);
    return true;
}

}  // namespace

VkContext* vk() {
    static VkContext context;
    static bool ok = false;
    static std::once_flag once;
    std::call_once(once, [] {
        ok = create(context, false);
        if (!ok && driver::custom()) {  // con el driver del usuario no arrancó: el del sistema, en este mismo arranque
            driver::give_up("could not create the instance, GPU or device");
            if (context.device) vkDestroyDevice(context.device, nullptr);
            if (context.instance) vkDestroyInstance(context.instance, nullptr);
            context = VkContext{};
            ok = create(context, true);
        }
    });
    return ok ? &context : nullptr;
}

namespace {
std::atomic<bool> g_device_lost{false};
std::atomic<bool> g_device_lost_reported{false};
std::atomic<DeviceLostReporter> g_device_lost_reporter{nullptr};

#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
const char* fault_address_type_name(VkDeviceFaultAddressTypeEXT t) {
    switch (t) {
        case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT: return "NONE";
        case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT: return "READ_INVALID";
        case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT: return "WRITE_INVALID";
        case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT: return "EXECUTE_INVALID";
        case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT: return "IP_UNKNOWN";
        case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT: return "IP_INVALID";
        case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT: return "IP_FAULT";
        default: return "UNKNOWN";
    }
}
#endif
}  // namespace

bool device_lost() { return g_device_lost.load(std::memory_order_acquire); }

void set_device_lost_reporter(DeviceLostReporter reporter) {
    g_device_lost_reporter.store(reporter, std::memory_order_release);
}

void report_device_lost(const char* where, uint64_t submit) {
    g_device_lost.store(true, std::memory_order_release);
    if (g_device_lost_reported.exchange(true, std::memory_order_acq_rel)) return;
    NVN_LOG("=== VK_ERROR_DEVICE_LOST (%s) ===\n", where ? where : "?");
    std::vector<uint64_t> fault_addrs;
#ifdef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
    if (VkContext* c = vk(); c && c->device && c->get_device_fault_info) {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        VkResult r = c->get_device_fault_info(c->device, &counts, nullptr);
        if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
            constexpr size_t kMaxAddr = 32, kMaxVendor = 32;
            constexpr VkDeviceSize kMaxBinary = 512ull << 10;
            counts.addressInfoCount = std::min<uint32_t>(counts.addressInfoCount, kMaxAddr);
            counts.vendorInfoCount = std::min<uint32_t>(counts.vendorInfoCount, kMaxVendor);
            const VkDeviceSize orig_bin_size = counts.vendorBinarySize;
            const bool want_bin = orig_bin_size > 0 && orig_bin_size <= kMaxBinary;
            counts.vendorBinarySize = want_bin ? orig_bin_size : 0;
            std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
            std::vector<uint8_t> binary(static_cast<size_t>(counts.vendorBinarySize));
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addrs.empty() ? nullptr : addrs.data();
            info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
            info.pVendorBinaryData = binary.empty() ? nullptr : binary.data();
            r = c->get_device_fault_info(c->device, &counts, &info);
            if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
                info.description[VK_MAX_DESCRIPTION_SIZE - 1] = '\0';
                NVN_LOG("device_fault: desc=\"%s\" addrs=%u vendors=%u vendor_bin=%llu\n",
                        info.description, counts.addressInfoCount, counts.vendorInfoCount,
                        static_cast<unsigned long long>(orig_bin_size));
                for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
                    const auto& a = addrs[i];
                    fault_addrs.push_back(static_cast<uint64_t>(a.reportedAddress));
                    NVN_LOG("device_fault addr[%u]: type=%s addr=%#llx precision=%llu\n", i,
                            fault_address_type_name(a.addressType),
                            static_cast<unsigned long long>(a.reportedAddress),
                            static_cast<unsigned long long>(a.addressPrecision));
                }
                for (uint32_t i = 0; i < counts.vendorInfoCount; ++i) {
                    auto v = vendors[i];
                    v.description[VK_MAX_DESCRIPTION_SIZE - 1] = '\0';
                    NVN_LOG("device_fault vendor[%u]: code=%#llx data=%#llx desc=\"%s\"\n", i,
                            static_cast<unsigned long long>(v.vendorFaultCode),
                            static_cast<unsigned long long>(v.vendorFaultData), v.description);
                }
                if (want_bin && counts.vendorBinarySize > 0) {
                    mkdir("/storage/emulated/0/MHRISE-debug", 0775);
                    if (FILE* f = fopen("/storage/emulated/0/MHRISE-debug/device_fault_vendor.bin", "wb")) {
                        fwrite(binary.data(), 1, static_cast<size_t>(counts.vendorBinarySize), f);
                        fclose(f);
                        NVN_LOG("device_fault: saved vendor binary (%llu bytes) to /storage/emulated/0/MHRISE-debug/device_fault_vendor.bin\n",
                                static_cast<unsigned long long>(counts.vendorBinarySize));
                    }
                }
            } else {
                NVN_LOG("device_fault: vkGetDeviceFaultInfoEXT(query): %s\n", vk_result_name(r));
            }
        } else {
            NVN_LOG("device_fault: vkGetDeviceFaultInfoEXT(counts): %s\n", vk_result_name(r));
        }
    } else {
        NVN_LOG("device_fault: unavailable on this device/driver\n");
    }
#endif
    if (DeviceLostReporter fn = g_device_lost_reporter.load(std::memory_order_acquire))
        fn(where, submit, fault_addrs.empty() ? nullptr : fault_addrs.data(), fault_addrs.size());
    fflush(stdout);
}

}  // namespace nvn
