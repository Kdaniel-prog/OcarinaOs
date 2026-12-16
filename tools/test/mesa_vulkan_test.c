/* Vulkan through unmodified Mesa (Venus): draws a triangle into an offscreen image and reads one pixel back. See docs/testing.md step 13. */
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mesa_vulkan_test_vertex.h"
#include "mesa_vulkan_test_fragment.h"

#define IMAGE_SIZE           64
#define BYTES_PER_PIXEL      4
#define EXPECTED_RED         51
#define EXPECTED_GREEN       153
#define EXPECTED_BLUE        255
#define COLOR_TOLERANCE      2
#define PHYSICAL_DEVICE_MAX  8
#define QUEUE_FAMILY_MAX     16
#define FENCE_TIMEOUT_NANOSECONDS 10000000000ULL
#define COLOR_FORMAT         VK_FORMAT_R8G8B8A8_UNORM

#define CHECK(call) do { VkResult check_result = (call); \
    if (check_result != VK_SUCCESS) { printf("[vulkan-test] FAILED: %s returned %d\n", #call, check_result); return 1; } } while (0)

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    uint32_t queue_family;
    VkQueue queue;
    VkImage image;
    VkDeviceMemory image_memory;
    VkImageView image_view;
    VkBuffer readback_buffer;
    VkDeviceMemory readback_memory;
    VkRenderPass render_pass;
    VkFramebuffer framebuffer;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    VkCommandPool command_pool;
    VkCommandBuffer command_buffer;
} renderer_t;

static int memory_type_find(renderer_t *renderer, uint32_t type_bits, VkMemoryPropertyFlags wanted, uint32_t *type_index) {
    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(renderer->physical_device, &properties);
    for (uint32_t index = 0; index < properties.memoryTypeCount; index++) {
        if ((type_bits & (1u << index)) && (properties.memoryTypes[index].propertyFlags & wanted) == wanted) {
            *type_index = index;
            return 1;
        }
    }
    return 0;
}

static int memory_allocate(renderer_t *renderer, VkMemoryRequirements requirements, VkMemoryPropertyFlags wanted,
                           VkDeviceMemory *memory) {
    VkMemoryAllocateInfo allocate_info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size };
    if (!memory_type_find(renderer, requirements.memoryTypeBits, wanted, &allocate_info.memoryTypeIndex)) {
        printf("[vulkan-test] FAILED: no memory type with flags 0x%x\n", wanted);
        return 1;
    }
    CHECK(vkAllocateMemory(renderer->device, &allocate_info, NULL, memory));
    return 0;
}

static int instance_and_device_create(renderer_t *renderer) {
    VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "ocarina-vulkan-test",
                                      .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo instance_info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application };
    CHECK(vkCreateInstance(&instance_info, NULL, &renderer->instance));
    VkPhysicalDevice physical_devices[PHYSICAL_DEVICE_MAX];
    uint32_t physical_device_count = PHYSICAL_DEVICE_MAX;
    VkResult result = vkEnumeratePhysicalDevices(renderer->instance, &physical_device_count, physical_devices);
    if ((result != VK_SUCCESS && result != VK_INCOMPLETE) || physical_device_count == 0) {
        printf("[vulkan-test] no Vulkan device (result %d)\n", result);
        return 1;
    }
    /* Prefer a real display adapter when a software ICD is also installed. */
    renderer->physical_device = physical_devices[0];
    for (uint32_t index = 0; index < physical_device_count; index++) {
        VkPhysicalDeviceProperties candidate;
        vkGetPhysicalDeviceProperties(physical_devices[index], &candidate);
        if (candidate.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
            candidate.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            renderer->physical_device = physical_devices[index];
            break;
        }
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(renderer->physical_device, &properties);
    printf("[vulkan-test] selected %04x:%04x type=%u\n", properties.vendorID, properties.deviceID, properties.deviceType);
    printf("[vulkan-test] device: %s (Vulkan %u.%u)\n", properties.deviceName,
           VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion));

    VkQueueFamilyProperties families[QUEUE_FAMILY_MAX];
    uint32_t family_count = QUEUE_FAMILY_MAX;
    vkGetPhysicalDeviceQueueFamilyProperties(renderer->physical_device, &family_count, families);
    renderer->queue_family = family_count;
    for (uint32_t index = 0; index < family_count && renderer->queue_family == family_count; index++)
        if (families[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) renderer->queue_family = index;
    if (renderer->queue_family == family_count) { printf("[vulkan-test] FAILED: no graphics queue\n"); return 1; }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                           .queueFamilyIndex = renderer->queue_family, .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo device_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                       .pQueueCreateInfos = &queue_info };
    CHECK(vkCreateDevice(renderer->physical_device, &device_info, NULL, &renderer->device));
    vkGetDeviceQueue(renderer->device, renderer->queue_family, 0, &renderer->queue);
    return 0;
}

static int targets_create(renderer_t *renderer) {
    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = COLOR_FORMAT,
        .extent = { IMAGE_SIZE, IMAGE_SIZE, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    CHECK(vkCreateImage(renderer->device, &image_info, NULL, &renderer->image));
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(renderer->device, renderer->image, &requirements);
    if (memory_allocate(renderer, requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &renderer->image_memory)) return 1;
    CHECK(vkBindImageMemory(renderer->device, renderer->image, renderer->image_memory, 0));
    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = renderer->image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = COLOR_FORMAT, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    CHECK(vkCreateImageView(renderer->device, &view_info, NULL, &renderer->image_view));

    VkBufferCreateInfo buffer_info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = IMAGE_SIZE * IMAGE_SIZE * BYTES_PER_PIXEL,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    CHECK(vkCreateBuffer(renderer->device, &buffer_info, NULL, &renderer->readback_buffer));
    vkGetBufferMemoryRequirements(renderer->device, renderer->readback_buffer, &requirements);
    if (memory_allocate(renderer, requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        &renderer->readback_memory)) return 1;
    CHECK(vkBindBufferMemory(renderer->device, renderer->readback_buffer, renderer->readback_memory, 0));
    return 0;
}

static int render_pass_create(renderer_t *renderer) {
    VkAttachmentDescription attachment = {
        .format = COLOR_FORMAT, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference reference = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                     .pColorAttachments = &reference };
    VkSubpassDependency dependency = {
        .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };
    VkRenderPassCreateInfo render_pass_info = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                                .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass,
                                                .dependencyCount = 1, .pDependencies = &dependency };
    CHECK(vkCreateRenderPass(renderer->device, &render_pass_info, NULL, &renderer->render_pass));
    VkFramebufferCreateInfo framebuffer_info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                 .renderPass = renderer->render_pass, .attachmentCount = 1,
                                                 .pAttachments = &renderer->image_view, .width = IMAGE_SIZE,
                                                 .height = IMAGE_SIZE, .layers = 1 };
    CHECK(vkCreateFramebuffer(renderer->device, &framebuffer_info, NULL, &renderer->framebuffer));
    return 0;
}

static int shader_module_create(renderer_t *renderer, const uint32_t *code, size_t size, VkShaderModule *module) {
    VkShaderModuleCreateInfo module_info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code };
    CHECK(vkCreateShaderModule(renderer->device, &module_info, NULL, module));
    return 0;
}

static int pipeline_create(renderer_t *renderer) {
    VkShaderModule vertex_module, fragment_module;
    if (shader_module_create(renderer, mesa_vulkan_test_vertex, sizeof(mesa_vulkan_test_vertex), &vertex_module) ||
        shader_module_create(renderer, mesa_vulkan_test_fragment, sizeof(mesa_vulkan_test_fragment), &fragment_module))
        return 1;
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = vertex_module, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = fragment_module, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo input_assembly = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                              .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport viewport = { 0.0f, 0.0f, IMAGE_SIZE, IMAGE_SIZE, 0.0f, 1.0f };
    VkRect2D scissor = { { 0, 0 }, { IMAGE_SIZE, IMAGE_SIZE } };
    VkPipelineViewportStateCreateInfo viewport_state = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                         .viewportCount = 1, .pViewports = &viewport,
                                                         .scissorCount = 1, .pScissors = &scissor };
    VkPipelineRasterizationStateCreateInfo rasterization = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                             .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                             .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo multisample = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState blend_attachment = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo color_blend = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                        .attachmentCount = 1, .pAttachments = &blend_attachment };
    VkPipelineLayoutCreateInfo layout_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    CHECK(vkCreatePipelineLayout(renderer->device, &layout_info, NULL, &renderer->pipeline_layout));
    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vertex_input, .pInputAssemblyState = &input_assembly, .pViewportState = &viewport_state,
        .pRasterizationState = &rasterization, .pMultisampleState = &multisample, .pColorBlendState = &color_blend,
        .layout = renderer->pipeline_layout, .renderPass = renderer->render_pass, .subpass = 0,
    };
    CHECK(vkCreateGraphicsPipelines(renderer->device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &renderer->pipeline));
    vkDestroyShaderModule(renderer->device, vertex_module, NULL);
    vkDestroyShaderModule(renderer->device, fragment_module, NULL);
    return 0;
}

static int commands_record_and_submit(renderer_t *renderer) {
    VkCommandPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = renderer->queue_family };
    CHECK(vkCreateCommandPool(renderer->device, &pool_info, NULL, &renderer->command_pool));
    VkCommandBufferAllocateInfo allocate_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                  .commandPool = renderer->command_pool,
                                                  .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    CHECK(vkAllocateCommandBuffers(renderer->device, &allocate_info, &renderer->command_buffer));
    VkCommandBufferBeginInfo begin_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkBeginCommandBuffer(renderer->command_buffer, &begin_info));
    VkClearValue clear = { .color = { { 0.0f, 0.0f, 0.0f, 1.0f } } };
    VkRenderPassBeginInfo pass_begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = renderer->render_pass,
                                         .framebuffer = renderer->framebuffer,
                                         .renderArea = { { 0, 0 }, { IMAGE_SIZE, IMAGE_SIZE } },
                                         .clearValueCount = 1, .pClearValues = &clear };
    vkCmdBeginRenderPass(renderer->command_buffer, &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(renderer->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer->pipeline);
    vkCmdDraw(renderer->command_buffer, 3, 1, 0, 0);
    vkCmdEndRenderPass(renderer->command_buffer);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { IMAGE_SIZE, IMAGE_SIZE, 1 } };
    vkCmdCopyImageToBuffer(renderer->command_buffer, renderer->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           renderer->readback_buffer, 1, &region);
    VkBufferMemoryBarrier host_barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = renderer->readback_buffer, .size = VK_WHOLE_SIZE,
    };
    vkCmdPipelineBarrier(renderer->command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, NULL, 1, &host_barrier, 0, NULL);
    CHECK(vkEndCommandBuffer(renderer->command_buffer));

    VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    CHECK(vkCreateFence(renderer->device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                            .pCommandBuffers = &renderer->command_buffer };
    CHECK(vkQueueSubmit(renderer->queue, 1, &submit, fence));
    CHECK(vkWaitForFences(renderer->device, 1, &fence, VK_TRUE, FENCE_TIMEOUT_NANOSECONDS));
    vkDestroyFence(renderer->device, fence, NULL);
    return 0;
}

static int color_matches(const uint8_t *pixel) {
    const int expected[] = { EXPECTED_RED, EXPECTED_GREEN, EXPECTED_BLUE };
    for (int channel = 0; channel < 3; channel++) {
        int difference = pixel[channel] - expected[channel];
        if (difference > COLOR_TOLERANCE || difference < -COLOR_TOLERANCE) return 0;
    }
    return 1;
}

static int pixels_check(renderer_t *renderer) {
    void *mapped;
    CHECK(vkMapMemory(renderer->device, renderer->readback_memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    const uint8_t *pixels = mapped;
    const uint8_t *center = pixels + ((IMAGE_SIZE / 2) * IMAGE_SIZE + IMAGE_SIZE / 2) * BYTES_PER_PIXEL;
    const uint8_t *corner = pixels;
    printf("[vulkan-test] center pixel %u %u %u %u, corner pixel %u %u %u %u\n",
           center[0], center[1], center[2], center[3], corner[0], corner[1], corner[2], corner[3]);
    int correct = color_matches(center) && !corner[0] && !corner[1] && !corner[2];
    vkUnmapMemory(renderer->device, renderer->readback_memory);
    if (!correct) { printf("[vulkan-test] FAILED: pixel colors\n"); return 1; }
    printf("[vulkan-test] triangle rendered and read back correctly\n");
    return 0;
}

static void renderer_destroy(renderer_t *renderer) {
    if (!renderer->device) {
        if (renderer->instance) vkDestroyInstance(renderer->instance, NULL);
        return;
    }
    vkDeviceWaitIdle(renderer->device);
    vkDestroyCommandPool(renderer->device, renderer->command_pool, NULL);
    vkDestroyPipeline(renderer->device, renderer->pipeline, NULL);
    vkDestroyPipelineLayout(renderer->device, renderer->pipeline_layout, NULL);
    vkDestroyFramebuffer(renderer->device, renderer->framebuffer, NULL);
    vkDestroyRenderPass(renderer->device, renderer->render_pass, NULL);
    vkDestroyBuffer(renderer->device, renderer->readback_buffer, NULL);
    vkFreeMemory(renderer->device, renderer->readback_memory, NULL);
    vkDestroyImageView(renderer->device, renderer->image_view, NULL);
    vkDestroyImage(renderer->device, renderer->image, NULL);
    vkFreeMemory(renderer->device, renderer->image_memory, NULL);
    vkDestroyDevice(renderer->device, NULL);
    vkDestroyInstance(renderer->instance, NULL);
}

int main(void) {
    renderer_t renderer;
    memset(&renderer, 0, sizeof(renderer));
    int failed = instance_and_device_create(&renderer) || targets_create(&renderer) || render_pass_create(&renderer) ||
                 pipeline_create(&renderer) || commands_record_and_submit(&renderer) || pixels_check(&renderer);
    renderer_destroy(&renderer);
    return failed;
}
