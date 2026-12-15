//
// Created by johnm on 4/1/2026.
//
// #JOHN - for now engine will be the one that defines the mem allocator but eventually this should probably be
// somewhere else #JOHN - this include order is touchy... should maybe be outside of here.
#include "VulkanEngine.h"
#include <volk.h>

#include "CustomMath.h"
#include "Matrix4D.h"
#include "OffscreenRenderImage.h"
#include "SDL3/SDL_log.h"
#include "SDL3/SDL_timer.h"
#include "VulkanDebugUtil.h"
#include "VulkanSwapchainResources.h"
#include "VulkanUtil.h"

#include <array>

VulkanEngine *VulkanEngine::Create()
{
    ScopedFunctionalQueue deletionQueue;
    vkchk(volkInitialize());

    int width = 640;
    int height = 480;

    std::optional<Platform> platform = CreatePlatform(width, height, deletionQueue.GetFunctionalQueueRef());
    if (!platform)
    {
        return nullptr;
    }

    // gpu context loads the volk instance / device functions... should be more explicit but whatever
    std::optional<GpuContext> gpuContext = CreateGpuContext(*platform, deletionQueue.GetFunctionalQueueRef());
    if (!gpuContext)
    {
        return nullptr;
    }

    VmaAllocatorCreateInfo allocatorCreateInfo = {};
    allocatorCreateInfo.flags = VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    allocatorCreateInfo.vulkanApiVersion = VK_API_VERSION_1_3; // #JOHN - this should be specified in a single place
    allocatorCreateInfo.physicalDevice = gpuContext->selectedPhysicalDeviceInfo.physicalDevice;
    allocatorCreateInfo.device = gpuContext->device;
    allocatorCreateInfo.instance = gpuContext->instance;

    VmaVulkanFunctions vulkanFunctions;
    vkchk(vmaImportVulkanFunctionsFromVolk(&allocatorCreateInfo, &vulkanFunctions));
    allocatorCreateInfo.pVulkanFunctions = &vulkanFunctions;

    VmaAllocator vmaAllocator;
    vkchk(vmaCreateAllocator(&allocatorCreateInfo, &vmaAllocator));

    deletionQueue.Register([vmaAllocator] { vmaDestroyAllocator(vmaAllocator); });

    ImmediateSubmitInfo immediateSubmit = CreateImmediateSubmitInfo(*gpuContext, deletionQueue);

    return new VulkanEngine(*platform, *gpuContext, vmaAllocator, immediateSubmit,
                            VkExtent2D{.width = static_cast<uint32_t>(width), .height = static_cast<uint32_t>(height)},
                            std::move(deletionQueue));
}

VulkanEngine::VulkanEngine(Platform inPlatform, GpuContext inGpuContext, VmaAllocator inVmaAllocator,
                           ImmediateSubmitInfo immediateSubmit, VkExtent2D inInitialExtent,
                           ScopedFunctionalQueue &&inDeletionQueue)
    : platform(inPlatform), gpuContext(inGpuContext), vmaAllocator(inVmaAllocator), immediateSubmit(immediateSubmit),
      // #JOHN - this "gpu context ref" is super duper dangerous seeming and a bad pattern...
      // should read modern C++ design...
      swapchainResources(gpuContext, inInitialExtent), deletionQueue(std::move(inDeletionQueue))

{
    deletionQueue.Register([this] { swapchainResources.ReleaseSwapchainResources(); });
}

bool VulkanEngine::init()
{
    int width = 640;
    int height = 480;

    // #JOHN this doesn't belong directly in the engine, but rather whatever represents our "draw passes" and this goes
    // into the "compute shader draws a picture with 16x16 lines" logic
    AttachmentImageAllocateDescriptorInfo(gpuContext.device, attachmentImageDescriptorInfo);

    pipelineObjects = CreatePipelineObjects(gpuContext.device, attachmentImageDescriptorInfo.descriptorSetLayout);
    deletionQueue.Register([this] { DestroyPipelineObjects(gpuContext.device, pipelineObjects); });

    VkExtent2D initialOffscreenRenderImage = {.width = static_cast<uint32_t>(width),
                                              .height = static_cast<uint32_t>(height)};

    offscreenRenderImageInfo = createAttachmentImageInfo(gpuContext.device, initialOffscreenRenderImage, vmaAllocator,
                                                         VK_FORMAT_R16G16B16A16_SFLOAT);

    deletionQueue.Register(
        [this] { DestroyAttachmentImageInfo(gpuContext.device, offscreenRenderImageInfo, vmaAllocator); });

    // #JOHN - manually do this for now, just because things are messy, don't submit until a design has been worked out
    // for this
    UpdateAttachmentImageDescriptorSet(gpuContext.device, offscreenRenderImageInfo,
                                       attachmentImageDescriptorInfo.descriptorSet);

    deletionQueue.Register(
        [this] { AttachmentImageDestroyDescriptorInformation(gpuContext.device, attachmentImageDescriptorInfo); });

    exampleMesh = LoadGPUMeshFromPath(immediateSubmit, vmaAllocator, "models/DamagedHelmet.glb");

    CreateMissingTextureExample();

    BigMeshBufferAllocateDescriptorInfo(gpuContext.device, mesh_buffer_descriptor_information);

    babysFirstGraphicsPipelineInfo =
        CreateBabysFirstGraphicsPipelineInfo(gpuContext, offscreenRenderImageInfo, mesh_buffer_descriptor_information);
    deletionQueue.Register(
        [this] { DestroyBabysFirstGraphicsPipelineInfo(gpuContext, babysFirstGraphicsPipelineInfo); });

    frameInFlightStructures = CreateFrameInFlightStructures(
        gpuContext.device, gpuContext.selectedPhysicalDeviceInfo.graphicsPresentQueueFamilyIndex, 3);
    deletionQueue.Register([this] { DestroyFrameInFlightStructures(gpuContext.device, frameInFlightStructures); });

    VkSemaphoreTypeCreateInfo globalTimelineSemaphoreTypeCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0 // starts at 0 so that 1 can mean that the first one is done
    };

    VkSemaphoreCreateInfo globalTimelineSemaphoreCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &globalTimelineSemaphoreTypeCreateInfo,
        .flags = 0,
    };
    vkchk(vkCreateSemaphore(gpuContext.device, &globalTimelineSemaphoreCreateInfo, nullptr, &globalTimelineSemaphore));

    DebugSetName(gpuContext.device, VK_OBJECT_TYPE_SEMAPHORE, globalTimelineSemaphore, "Global Timeline Semaphore");

    deletionQueue.Register([this] { vkDestroySemaphore(gpuContext.device, globalTimelineSemaphore, nullptr); });

    // #JOHN - this management and "post upload" work should really be moved out of this "engine" thing
    // honestly move this into the allocate please it is very ugly and you are already assuming it happens once #JOHN
    VkDescriptorBufferInfo buffer_info = {.buffer = exampleMesh.vertexBuffer, .range = VK_WHOLE_SIZE};
    VkWriteDescriptorSet writeVertexBufferToDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                          .dstSet = mesh_buffer_descriptor_information.descriptorSet,
                                                          .dstBinding = 0,
                                                          .dstArrayElement = 0,
                                                          .descriptorCount = 1,
                                                          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                          .pBufferInfo = &buffer_info};
    vkUpdateDescriptorSets(gpuContext.device, 1, &writeVertexBufferToDescriptorSet, 0, nullptr);

    deletionQueue.Register(
        [this] { BigMeshBufferDestroyDescriptorInformation(gpuContext.device, mesh_buffer_descriptor_information); });

    deletionQueue.Register([this] { DestroyGpuMesh(vmaAllocator, exampleMesh); });

    return true;
}

void VulkanEngine::Iterate()
{
    // update random stuff that isn't quite rendering
    camera.Update(deltaTime);

    // render image and present to swapchain
    RenderAndPresentToSwapchain();

    // update what frame we are on for the frames in flight structures
    currentFrame++;
    float prevTime = elapsedTime;
    elapsedTime = SDL_GetTicksNS() / 1000000000.0;
    deltaTime = elapsedTime - prevTime;
}

void VulkanEngine::OnWindowSizeChanged()
{
    int width, height;
    // there is window size, and window size in pixels... for us we are just going to use the pixel size for now for
    // the renderer
    if (SDL_GetWindowSizeInPixels(platform.window, &width, &height))
    {
        swapchainResources.SetDefaultExtent({static_cast<uint32_t>(width), static_cast<uint32_t>(height)});
    }
    else
    {
        SDL_Log("Failed to get window size: %s\n", SDL_GetError());
        std::abort();
    }
}

void VulkanEngine::WaitForDeviceIdle() const
{
    // once we should close, we wait for the device to be idle:
    if (gpuContext.device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(gpuContext.device);
    }
}

void VulkanEngine::HandleJoyStickEvent(SDL_Event *event)
{
    // #JOHN - want to eventually have a more robust input system that doesn't live in this already bloated file
    // for now, just forward the event to the camera
    camera.HandleJoystickEvent(event);
}

void VulkanEngine::RenderToOffscreenImage(VkCommandBuffer commandBuffer)
{
    // transfer our offscreen render image to be optimal for transfer dst
    // transition the swapchain image from undefined to "writable"
    // wait for "blit" to finish, transfer must be done before clear
    TransitionVkImageFormat({
        .cmd = commandBuffer,
        .srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        .srcAccessMask = 0, // don't need to make any data available, its gonna be cleared
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .image = offscreenRenderImageInfo.offscreenImage,
    });

    // bind the pipeline
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineObjects.pipeline);

    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineObjects.layout, 0, 1,
                            &attachmentImageDescriptorInfo.descriptorSet, 0, nullptr);

    // #JOHN - this should be.... the size of the offscreen render target actually like the image itself...
    auto [width, height] = offscreenRenderImageInfo.extent;
    vkCmdDispatch(commandBuffer, ceil(width / 16.0), ceil(height / 16.0), 1);

    // wait for the compute pass to finish writing to it and then transition to a color attachment
    TransitionVkImageFormat({
        .cmd = commandBuffer,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .image = offscreenRenderImageInfo.offscreenImage,
    });

    // #JOHN - this should only really happen once at the beginning... but since I don't really have a convenient
    // "startup command buffer' I am going to transition the depth attachment to depth optimal at the top of every frame
    // (needs cleanup)
    TransitionVkImageFormat({
        .cmd = commandBuffer,
        .srcStageMask =
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT_KHR | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT_KHR,
        .srcAccessMask =
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT_KHR | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT_KHR,
        .dstStageMask =
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT_KHR | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT_KHR,
        .dstAccessMask =
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT_KHR | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT_KHR,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        .image = offscreenRenderImageInfo.depthAttachmentImage,
        .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
    });

    // bind the graphics pipeline
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, babysFirstGraphicsPipelineInfo.graphicsPipeline);

    VkRenderingAttachmentInfo color_attachment_info = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = offscreenRenderImageInfo.offscreenImageView,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, // even tho we don't really need to know this
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingAttachmentInfo depthAttachmentInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = offscreenRenderImageInfo.depthAttachmentImageView,
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        // #john - what are the load ops and store ops again durrrr
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,       // even tho we don't really need to know this
        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, // discard depth after this pass
        .clearValue = {0.0f},
    };
    VkRenderingInfo rendering_info = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {offscreenRenderImageInfo.extent}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_attachment_info,
        .pDepthAttachment = &depthAttachmentInfo,
    };

    vkCmdBeginRendering(commandBuffer, &rendering_info);

    // set dynamic viewport state.
    VkViewport viewport = {.x = 0.0f,
                           .y = 0.0f,
                           .width = static_cast<float>(offscreenRenderImageInfo.extent.width),
                           .height = static_cast<float>(offscreenRenderImageInfo.extent.height),
                           .minDepth = 0.0f,
                           .maxDepth = 1.0f};
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    VkRect2D scissor = {{.x = 0, .y = 0}, offscreenRenderImageInfo.extent};
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

    // draw here
    float aspectRatio =
        static_cast<float>(offscreenRenderImageInfo.extent.width) / offscreenRenderImageInfo.extent.height;
    // #JOHN - this should really be encapsulated better it shouldn't have to know about this and I should just do a
    // final rotation transfer
    if ((swapchainResources.GetCurrentTransform() & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) ||
        (swapchainResources.GetCurrentTransform() & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR))
    {
        aspectRatio = 1.0f / aspectRatio;
    }
    Matrix4D matrixToUpload = MakeRevInfiniteProjection(deg2rad(60.0f), aspectRatio, .1f) * camera.GetViewMatrix() *
                              Matrix4D::Translate({0, 0, 6}) * Matrix4D::MakeRotationY(elapsedTime);
    matrixToUpload = swapchainResources.GetRequiredTransformMatrix() * matrixToUpload;
    GPUPushConstants push_constants{matrixToUpload};
    vkCmdPushConstants(commandBuffer, babysFirstGraphicsPipelineInfo.graphicsPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
                       0, sizeof(GPUPushConstants), &push_constants);

    vkCmdBindIndexBuffer(commandBuffer, exampleMesh.indexBuffer, 0, VK_INDEX_TYPE_UINT32);

    // bind the descriptor set to the actual pipeline for the vertex buffer (post buffer device address sadness
    // #android)
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            babysFirstGraphicsPipelineInfo.graphicsPipelineLayout, 0, 1,
                            &mesh_buffer_descriptor_information.descriptorSet, 0, nullptr);

    vkCmdDrawIndexed(commandBuffer, exampleMesh.indexCount, 1, 0, 0, 0);

    vkCmdEndRendering(commandBuffer);

    // after the offscreen image has been written to, convert it to be transferred over to the swapchain image
    TransitionVkImageFormat({
        .cmd = commandBuffer,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .image = offscreenRenderImageInfo.offscreenImage,
    });
}

void VulkanEngine::BlitOffscreenImageToSwapchainImage(VkCommandBuffer commandBuffer,
                                                      AcquiredSwapchainImageInfo &acquiredSwapchainInfo)
{
    // Transition our acquired image to be ready for blit
    TransitionVkImageFormat({
        .cmd = commandBuffer,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = 0,
        .dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .image = acquiredSwapchainInfo.image,
    });

    {
        // now it is time to set up the actual blit from the offscreen image into the swapchain image
        // same subresource layers for both since we don't care about mipmaps and just want color
        VkImageSubresourceLayers blitLayers = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, // we only care about the color by the time we are at the swapchain
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };

        // src == offscreen render target
        VkOffset3D srcOffsets[2];
        srcOffsets[0] = {.x = 0, .y = 0, .z = 0};
        srcOffsets[1] = {.x = static_cast<int32_t>(offscreenRenderImageInfo.extent.width),
                         .y = static_cast<int32_t>(offscreenRenderImageInfo.extent.height),
                         .z = 1};

        VkOffset3D dstOffsets[2];
        dstOffsets[0] = {.x = 0, .y = 0, .z = 0};
        dstOffsets[1] = {.x = static_cast<int32_t>(acquiredSwapchainInfo.extent.width),
                         .y = static_cast<int32_t>(acquiredSwapchainInfo.extent.height),
                         .z = 1};

        VkImageBlit2 offscreenToSwapchainBlit = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
            .pNext = nullptr,
            .srcSubresource = blitLayers,
            .srcOffsets = {srcOffsets[0], srcOffsets[1]},
            .dstSubresource = blitLayers,
            .dstOffsets = {dstOffsets[0], dstOffsets[1]},
        };

        // le sigh, another struct to make here
        VkBlitImageInfo2 blitImageInfo = {
            .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
            .srcImage = offscreenRenderImageInfo.offscreenImage,
            .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .dstImage = acquiredSwapchainInfo.image,
            .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .regionCount = 1,
            .pRegions = &offscreenToSwapchainBlit,
            .filter = VK_FILTER_LINEAR,
        };

        vkCmdBlitImage2(commandBuffer, &blitImageInfo);
    }
}

void VulkanEngine::RenderAndPresentToSwapchain()
{
    // Get this frame's sync primitives and command buffer and stuff:
    // #JOHN this really needs to not be an optional... also maybe it should have it's own deletion queue?
    PerFrameInFlightStructure &frameStruct = GetFrameInFlightStructure(frameInFlightStructures, currentFrame);

    // ensure that the gpu is done up until the frame we are trying to access:
    // so it waits until it "hits" a given value... so == at least
    if (frameStruct.frameSubmitted != 0)
    {
        // 0 means uninitialized... only "valid" value we should use for an unsigned int. Otherwise don't wait nothing
        // submitted for this frame of work
        VkSemaphoreWaitInfo waitInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &globalTimelineSemaphore,
            .pValues = &frameStruct.frameSubmitted // #JOHN this isn't submitted yet... needs to be uhhh
        };
        vkchk(vkWaitSemaphores(gpuContext.device, &waitInfo, 1000000000));
    }

    std::optional<AcquiredSwapchainImageInfo> acquiredImageInfo =
        swapchainResources.AcquireNextImage(frameStruct.imageAcquiredSemaphore);
    if (!acquiredImageInfo)
    {
        return;
    }

    if (acquiredImageInfo->extent.width != offscreenRenderImageInfo.extent.width ||
        acquiredImageInfo->extent.height != offscreenRenderImageInfo.extent.height)
    {
        ResizeOffscreenRenderTarget();
    }

    // reset the command buffer associated with this frame
    vkResetCommandBuffer(frameStruct.commandBuffer, 0);

    VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    };

    vkBeginCommandBuffer(frameStruct.commandBuffer, &beginInfo);

    RenderToOffscreenImage(frameStruct.commandBuffer);

    BlitOffscreenImageToSwapchainImage(frameStruct.commandBuffer, *acquiredImageInfo);

    // transition swapchain image from being blit to present
    TransitionVkImageFormat({
        .cmd = frameStruct.commandBuffer,
        .srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_NONE,
        .dstAccessMask = 0,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .image = acquiredImageInfo->image,
    });

    vkEndCommandBuffer(frameStruct.commandBuffer);

    // Submit command buffer to the queue
    VkCommandBufferSubmitInfo cmdSubmitInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = frameStruct.commandBuffer,
    };

    VkSemaphoreSubmitInfo semaphoreWaitInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = frameStruct.imageAcquiredSemaphore,
        .stageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
    };

    const uint64_t frameComplete = nextSubmitValue++;
    frameStruct.frameSubmitted = frameComplete; // ngl this is a littttle confusing with how I did the indexing.

    const std::array signalInfos{VkSemaphoreSubmitInfo{
                                     .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                     .semaphore = acquiredImageInfo->imageReadyToPresentSemaphore,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 },
                                 VkSemaphoreSubmitInfo{
                                     .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                     .semaphore = globalTimelineSemaphore,
                                     .value = frameComplete,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 }};

    // gonna use the V1 submit info since that seems more simple
    VkSubmitInfo2 submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .pNext = nullptr,
        .flags = 0, // don't care about protected submissions :D
        .waitSemaphoreInfoCount = 1,
        .pWaitSemaphoreInfos = &semaphoreWaitInfo,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cmdSubmitInfo,
        // when this is signaled, then the image is presentable to a swapchain and in the right format
        .signalSemaphoreInfoCount = static_cast<uint32_t>(signalInfos.size()),
        .pSignalSemaphoreInfos = signalInfos.data(),
    };
    vkchk(vkQueueSubmit2(gpuContext.graphicsPresentQueue, 1, &submitInfo, VK_NULL_HANDLE));

    swapchainResources.PresentImage(gpuContext.graphicsPresentQueue, acquiredImageInfo->imageReadyToPresentSemaphore,
                                    acquiredImageInfo->imageIndex);
}

void VulkanEngine::ResizeOffscreenRenderTarget()
{
    if (swapchainResources.GetExtent().width == 0 || swapchainResources.GetExtent().height == 0)
    {
        // on 0 size, just like... don't do anything and keep the old one around in memory
        return;
    }
    // recreate the offscreen image to be the same size as the swapchain...
    // if the image size is 0 in any dimension, just delete it and set it to nullopt for now
    // #JOHN - the logic here is messed up, keep going for now.

    // #JOHN - this is a per-swapchain resource, so the only reason this works at the moment is because the swapchain
    // currently waits on idle before doing anything, which means that old resources aren't in use and can be destroyed
    // before creation. The real pattern for these swapchain resources you want is more like:
    // swapchain resize -> create new ones -> mark old ones as retired -> top of frame where no longer in use delete
    DestroyAttachmentImageInfo(gpuContext.device, offscreenRenderImageInfo, vmaAllocator);

    // maybe this should be stored in something idk. (repeated format is red flag-y)
    offscreenRenderImageInfo = createAttachmentImageInfo(gpuContext.device, swapchainResources.GetExtent(),
                                                         vmaAllocator, VK_FORMAT_R16G16B16A16_SFLOAT);
    UpdateAttachmentImageDescriptorSet(gpuContext.device, offscreenRenderImageInfo,
                                       attachmentImageDescriptorInfo.descriptorSet);
}

// this should not exist but don't want to think about the iteration of each byte
struct byteRGBAPixel
{
    unsigned char r = 0;
    unsigned char g = 0;
    unsigned char b = 0;
    unsigned char a = 0;
};

void VulkanEngine::CreateMissingTextureExample()
{
    // create a buffer for a magenta and black garry's mod like texture
    // 16x16 x 4 bytes
    std::vector<byteRGBAPixel> data(16 * 16);

    // 2x2 checkerboard pattern
    for (int row = 0; row < 4; row++)
    {
        int colInit = (row % 2 == 0) ? 0 : 1;
        for (; colInit < 4; colInit++)
        {
            // set the 2x2 at this point to be magenta (255, 0, 255, 255) since rgba
            // this isn't right but will be fun to see in a capture...
            int startFillRow = row * 2;
            int startFillCol = colInit * 2;
            for (int i = startFillRow; i < startFillRow + 2; i++)
            {
                for (int j = startFillCol; j < startFillCol + 2; j++)
                {
                    data[16 * i + j] = {255, 0, 255, 255};
                }
            }
        }
    }

    for (int i = 0; i < 16; i++)
    {
        for (int j = 0; j < 16; j++)
        {
            if (((i + j) % 2) == 0)
            {
                data[16 * i + j] = {255, 0, 255, 255};
            }
            else
            {
                data[16 * i + j] = {0, 0, 0, 255};
            }
        }
    }

    // #JOHN - todo before merging - no mip levels! seems like a problem...
    const char *debugName = "Default Missing Texture";
    // #JOHN - should really learn about spans w/ buffer type to see if it fixes this whole "get byte size and
    // implicitly cast to void" thing...
    // already problematic that this is called "create image info" since it is doing more than that...
    // really need to separate VkImage creation from uploading.
    CopyQueueImageInput createImageInfo = {
        .data = data.data(),
        .dataSizeInBytes = data.size() * sizeof(byteRGBAPixel),
        .pDebugName = debugName,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {16, 16, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
    };

    missingTextureExample = CopyImageToDeviceLocal(vmaAllocator, immediateSubmit, createImageInfo);

    // queue up the deletion of the texture (assumed to live until end of program).
    deletionQueue.Register([this] {
        vkDestroyImageView(gpuContext.device, missingTextureExample.imageView, nullptr);
        vmaDestroyImage(vmaAllocator, missingTextureExample.image, missingTextureExample.imageAlloc);
    });
}
