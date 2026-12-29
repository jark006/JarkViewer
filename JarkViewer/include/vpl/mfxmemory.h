/*############################################################################
  # Copyright Intel Corporation
  #
  # SPDX-License-Identifier: MIT
  ############################################################################*/

#ifndef __MFXMEMORY_H__
#define __MFXMEMORY_H__
#include "mfxsession.h"
#include "mfxstructures.h"

#ifdef __cplusplus
extern "C"
{
#endif

/*!
   @brief
      Returns surface which can be used as input for VPP.

      VPP should be initialized before this call.
      Surface should be released with mfxFrameSurface1::FrameInterface.Release(...) after usage. The value of mfxFrameSurface1::Data.Locked for the returned surface is 0.


   @param[in]  session Session handle.
   @param[out] surface   Pointer is set to valid mfxFrameSurface1 object.

   @return
   MFX_ERR_NONE The function completed successfully. \n
   MFX_ERR_NULL_PTR If double-pointer to the @p surface is NULL. \n
   MFX_ERR_INVALID_HANDLE If @p session was not initialized. \n
   MFX_ERR_NOT_INITIALIZED If VPP was not initialized (allocator needs to know surface size from somewhere). \n
   MFX_ERR_MEMORY_ALLOC In case of any other internal allocation error. \n
   MFX_WRN_ALLOC_TIMEOUT_EXPIRED In case of waiting timeout expired (if set with mfxExtAllocationHints).

   @since This function is available since API version 2.0.

*/
mfxStatus MFX_CDECL MFXMemory_GetSurfaceForVPP(mfxSession session, mfxFrameSurface1** surface);

/*!
   @brief
      Returns surface which can be used as output of VPP.

      VPP should be initialized before this call.
      Surface should be released with mfxFrameSurface1::FrameInterface.Release(...) after usage. The value of mfxFrameSurface1::Data.Locked for the returned surface is 0.


   @param[in]  session Session handle.
   @param[out] surface   Pointer is set to valid mfxFrameSurface1 object.

   @return
   MFX_ERR_NONE The function completed successfully. \n
   MFX_ERR_NULL_PTR If double-pointer to the @p surface is NULL. \n
   MFX_ERR_INVALID_HANDLE If @p session was not initialized. \n
   MFX_ERR_NOT_INITIALIZED If VPP was not initialized (allocator needs to know surface size from somewhere). \n
   MFX_ERR_MEMORY_ALLOC In case of any other internal allocation error. \n
   MFX_WRN_ALLOC_TIMEOUT_EXPIRED In case of waiting timeout expired (if set with mfxExtAllocationHints).

   @since This function is available since API version 2.1.

*/
mfxStatus MFX_CDECL MFXMemory_GetSurfaceForVPPOut(mfxSession session, mfxFrameSurface1** surface);

/*! Alias for MFXMemory_GetSurfaceForVPP function. */
#define MFXMemory_GetSurfaceForVPPIn MFXMemory_GetSurfaceForVPP

/*!
   @brief
    Returns a surface which can be used as input for the encoder.

    Encoder should be initialized before this call.
    Surface should be released with mfxFrameSurface1::FrameInterface.Release(...) after usage. The value of mfxFrameSurface1::Data.Locked for the returned surface is 0.



   @param[in]  session Session handle.
   @param[out] surface   Pointer is set to valid mfxFrameSurface1 object.

   @return
   MFX_ERR_NONE The function completed successfully.\n
   MFX_ERR_NULL_PTR If surface is NULL.\n
   MFX_ERR_INVALID_HANDLE If session was not initialized.\n
   MFX_ERR_NOT_INITIALIZED If the encoder was not initialized (allocator needs to know surface size from somewhere).\n
   MFX_ERR_MEMORY_ALLOC In case of any other internal allocation error. \n
   MFX_WRN_ALLOC_TIMEOUT_EXPIRED In case of waiting timeout expired (if set with mfxExtAllocationHints).

   @since This function is available since API version 2.0.

*/
mfxStatus MFX_CDECL MFXMemory_GetSurfaceForEncode(mfxSession session, mfxFrameSurface1** surface);

/*!
   @brief
    Returns a surface which can be used as output of the decoder.

    Decoder should be initialized before this call.
    Surface should be released with mfxFrameSurface1::FrameInterface.Release(...) after usage. The value of mfxFrameSurface1::Data.Locked for the returned surface is 0.'

    @note This function was added to simplify transition from legacy surface management to the proposed internal allocation approach.
    Previously, the user allocated surfaces for the working pool and fed them to the decoder using DecodeFrameAsync calls. With MFXMemory_GetSurfaceForDecode
    it is possible to change the existing pipeline by just changing the source of work surfaces.
    Newly developed applications should prefer direct usage of DecodeFrameAsync with internal allocation.


   @param[in]  session Session handle.
   @param[out] surface   Pointer is set to valid mfxFrameSurface1 object.

   @return
   MFX_ERR_NONE The function completed successfully.\n
   MFX_ERR_NULL_PTR If surface is NULL.\n
   MFX_ERR_INVALID_HANDLE If session was not initialized.\n
   MFX_ERR_NOT_INITIALIZED If the decoder was not initialized (allocator needs to know surface size from somewhere).\n
   MFX_ERR_MEMORY_ALLOC Other internal allocation error. \n
   MFX_WRN_ALLOC_TIMEOUT_EXPIRED In case of waiting timeout expired (if set with mfxExtAllocationHints).

   @since This function is available since API version 2.0.

*/
mfxStatus MFX_CDECL MFXMemory_GetSurfaceForDecode(mfxSession session, mfxFrameSurface1** surface);

#ifdef ONEVPL_EXPERIMENTAL

MFX_PACK_BEGIN_STRUCT_W_PTR()
typedef struct {
    mfxSurfaceInterface SurfaceInterface;

    mfxHDL texture2D;                           /*!< Pointer to texture, type ID3D11Texture2D* */
    mfxHDL reserved[7];
} mfxSurfaceD3D11Tex2D;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
typedef struct {
    mfxSurfaceInterface SurfaceInterface;

    mfxHDL vaDisplay;                           /*!< Object of type VADisplay. */
    mfxU32 vaSurfaceID;                         /*!< Object of type VASurfaceID. */
    mfxU32 reserved1;

    mfxHDL reserved[6];
} mfxSurfaceVAAPI;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
/*!
   Optional extension buffer, which can be attached to mfxSurfaceHeader::ExtParam
   (second parameter of mfxFrameSurfaceInterface::Export) in order to pass OCL parameters
   during mfxFrameSurface1 exporting to OCL surface.
   If buffer is not provided all resources will be created by oneAPI Video Processing Library (oneVPL) RT internally.
*/
typedef struct {
    mfxExtBuffer    Header;                     /*!< Extension buffer header. Header.BufferId must be equal to MFX_EXTBUFF_EXPORT_SHARING_DESC_OCL. */

    mfxHDL ocl_context;                         /*!< Object of type cl_context (OpenCL context). */
    mfxHDL ocl_command_queue;                   /*!< Object of type cl_command_queue (OpenCL command queue). */

    mfxHDL reserved[8];
} mfxExtSurfaceOpenCLImg2DExportDescription;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
typedef struct {
    mfxSurfaceInterface SurfaceInterface;

    mfxHDL ocl_context;                         /*!< Object of type cl_context (OpenCL context). */
    mfxHDL ocl_command_queue;                   /*!< Object of type cl_command_queue (OpenCL command queue). */

    mfxHDL ocl_image[4];                        /*!< Object of type cl_mem[4] (array of 4 OpenCL 2D images). */
    mfxU32 ocl_image_num;                       /*!< Number of valid images (planes), depends on color format. */

    mfxHDL reserved[8];
} mfxSurfaceOpenCLImg2D;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
/*!
   Optional extension buffer, which can be attached to mfxSurfaceHeader::ExtParam
   (second parameter of mfxFrameSurfaceInterface::Export) in order to pass D3D12 parameters
   during mfxFrameSurface1 exporting to D3D12 resource.
   If buffer is not provided all resources will be created by oneAPI Video Processing Library (oneVPL) RT internally.
*/
typedef struct {
    mfxExtBuffer    Header;                     /*!< Extension buffer header. Header.BufferId must be equal to MFX_EXTBUFF_EXPORT_SHARING_DESC_D3D12. */

    mfxHDL d3d12Device;                         /*!< Pointer to D3D12 Device, type ID3D12Device*. */

    mfxHDL reserved[9];
} mfxExtSurfaceD3D12Tex2DExportDescription;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
typedef struct {
    mfxSurfaceInterface SurfaceInterface;

    mfxHDL texture2D;                           /*!< Pointer to D3D12 resource, type ID3D12Resource*. */

    mfxHDL reserved[7];
} mfxSurfaceD3D12Tex2D;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
/*!
   Optional extension buffer, which can be attached to mfxSurfaceHeader::ExtParam
   (second parameter of mfxFrameSurfaceInterface::Export) in order to pass Vulkan parameters
   during mfxFrameSurface1 exporting to Vulkan surface.
   If buffer is not provided all resources will be created by oneAPI Video Processing Library (oneVPL) RT internally.

   The provided device must meet the device requirements described with mfxSurfaceVulkanImg2D; they are the
   same for import and export. The instance, physical device and device must stay valid until all exported
   surfaces are released.

   When the buffer is not provided, the runtime creates the device itself. It has exactly one queue, which the
   runtime reports in mfxSurfaceVulkanImg2D::queueFamilyIndex and queueIndex of every exported surface; the
   application must take the queue from these fields and not derive it on its own. The application may use
   that queue to consume exported images.
   On Linux this device enables the Linux extensions listed with mfxSurfaceVulkanImg2D, and
   samplerYcbcrConversion where supported. Its queue is currently queue 0 of the lowest indexed queue family
   whose queueFlags include VK_QUEUE_GRAPHICS_BIT, VK_QUEUE_COMPUTE_BIT or VK_QUEUE_TRANSFER_BIT, and the
   runtime never uses it.
*/
typedef struct {
    mfxExtBuffer    Header;                     /*!< Extension buffer header. Header.BufferId must be equal to MFX_EXTBUFF_EXPORT_SHARING_DESC_VULKAN. */

    mfxHDL instance;                            /*!< Object of type VkInstance (Vulkan instance). */
    mfxHDL physicalDevice;                      /*!< Object of type VkPhysicalDevice (Vulkan physical device). */
    mfxHDL device;                              /*!< Object of type VkDevice (Vulkan device). */

    mfxU32 apiVersion;                          /*!< Vulkan core version usable on device: the smaller of the instance's effective
                                                     API version (1.0 if VkApplicationInfo is omitted or its apiVersion is 0) and
                                                     VkPhysicalDeviceProperties::apiVersion of physicalDevice.
                                                     0 means "not declared", the version check is then skipped. */
    mfxU32 enabledExtensionCount;               /*!< VkDeviceCreateInfo::enabledExtensionCount. 0 means "not declared", the extension
                                                     check is then skipped. */
    const mfxChar* const* ppEnabledExtensionNames; /*!< VkDeviceCreateInfo::ppEnabledExtensionNames, enabledExtensionCount entries.
                                                        Read only during mfxFrameSurfaceInterface::Export, the application may free
                                                        it once the call returns. */
    mfxU32 requiredUsage;                       /*!< Additional VkImageUsageFlags the exported image must support; 0 for none.
                                                     Only available with an application device. Without this structure the runtime
                                                     creates the device and the image has its default usage; with it, instance,
                                                     physicalDevice and device are all required, and a partly filled structure is
                                                     rejected.
                                                     Allowed bits:
                                                     - shared export (the image aliases the runtime's frame): VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                                       and VK_IMAGE_USAGE_SAMPLED_BIT;
                                                     - copy export: the bits above plus VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                                       VK_IMAGE_USAGE_STORAGE_BIT and VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT.
                                                     If bits beyond the shared ones are requested, the runtime uses a copy export when
                                                     MFX_SURFACE_FLAG_EXPORT_COPY is allowed, otherwise the export fails. Other bits are
                                                     rejected. On Linux the export also fails if the complete usage (default usage plus
                                                     requiredUsage) is not supported for the frame's format, DRM format modifier and size.
                                                     A shared image is read-only whatever usage mfxSurfaceVulkanImg2D::usage reports. */
    mfxU32 reserved1;                           /*!< Explicit padding; must be zero. */

    mfxHDL reserved[7];                         /*!< Reserved for future expansion; must be zero. */
} mfxExtSurfaceVulkanImg2DExportDescription;
MFX_PACK_END()

MFX_PACK_BEGIN_STRUCT_W_PTR()
/*!
   Vulkan 2D image shared with the runtime.

   Vulkan sharing is supported in 64-bit builds only. VkImage and VkDeviceMemory are 64-bit non-dispatchable
   handles on every platform, and image2D and image2DMemory, being mfxHDL, can hold them only in 64-bit builds.
   A 32-bit runtime rejects Vulkan surfaces on import and export.

   Device requirements (import and export). The device is mfxSurfaceVulkanImg2D::device on import and
   mfxExtSurfaceVulkanImg2DExportDescription::device on export.

   Linux: frames are shared as DMA-BUF handles and the runtime never submits work to the device. The device
   must be created on the same GPU as the VA-API display of the session, with Vulkan 1.1 or newer, and with
   these device extensions enabled: VK_KHR_external_memory_fd, VK_EXT_external_memory_dma_buf,
   VK_EXT_image_drm_format_modifier and VK_EXT_queue_family_foreign. Sampling NV12 or P010 images additionally
   requires the samplerYcbcrConversion feature.

   Windows: frames are shared as D3D11 textures. The device must be created on the same adapter as the D3D11
   device of the session, with Vulkan 1.1 or newer and VK_KHR_external_memory_win32 enabled. The runtime
   creates Vulkan images on this device from its D3D11 textures (the exported image, or the copy destination of
   an import), so the device must support images with VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT for the
   format and size of the frame, as reported by vkGetPhysicalDeviceImageFormatProperties2.

   Vulkan provides no query for the API version or the extensions a device was created with, so the
   application declares them in apiVersion, enabledExtensionCount and ppEnabledExtensionNames. A value of 0
   means "not declared", and the corresponding check is skipped.
   - Linux: a declared apiVersion below 1.1 is rejected, and so is a declared extension list that lacks any of
     the required extensions.
   - Windows: a declared apiVersion below 1.1 is rejected. The extension list is not checked; it is only
     reported back on export.
   The runtime cannot verify what was actually enabled. Creating the device as declared remains the
   application's responsibility, and a device without the required extensions results in invalid Vulkan usage.

   Checking an exported surface (both platforms). A runtime built with an earlier version of this header
   accepts the export request and returns a smaller structure: it does not fill the fields after
   image2DMemory, and it ignores mfxExtSurfaceVulkanImg2DExportDescription::requiredUsage. After a successful
   Export the application must therefore:
   - compare SurfaceInterface.Header.StructSize of the returned surface with sizeof(mfxSurfaceVulkanImg2D).
     If it is smaller, the application must not read any field after image2DMemory, and should release the
     surface with SurfaceInterface.Release and not use the image in Vulkan;
   - otherwise, when requiredUsage was set, check that mfxSurfaceVulkanImg2D::usage contains every requested
     bit, and release the surface if it does not.

   On Linux the image is backed by a DMA-BUF and the following applies.

   Formats: the VkFormat corresponds to the FourCC of the frame as follows, other FourCCs cannot be shared:
   MFX_FOURCC_NV12 - VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, MFX_FOURCC_P010 -
   VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, MFX_FOURCC_RGB4 - VK_FORMAT_B8G8R8A8_UNORM,
   MFX_FOURCC_BGR4 - VK_FORMAT_R8G8B8A8_UNORM.

   Ownership: the runtime accesses the memory through the media driver, outside of Vulkan, and never
   synchronizes with a Vulkan queue. Queue family ownership transfers with the runtime therefore use the queue
   family in mfxSurfaceVulkanImg2D::handoverQueueFamily, called the runtime family below, and the layout in
   mfxSurfaceVulkanImg2D::handoverLayout, called the hand-over layout below. On export the application takes
   both from these fields; on import it sets them to these values. Today they are VK_QUEUE_FAMILY_FOREIGN_EXT
   (VK_EXT_queue_family_foreign must be enabled on the device) and VK_IMAGE_LAYOUT_GENERAL; VK_QUEUE_FAMILY_EXTERNAL is not suitable, it stands for the same
   driver only.

   Exported images (mfxFrameSurfaceInterface::Export):
   - tiling is VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, with the DRM format modifier chosen by the media driver;
   - the default usage is VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT; an image exported with
     MFX_SURFACE_FLAG_EXPORT_COPY additionally has VK_IMAGE_USAGE_TRANSFER_DST_BIT. With an application device,
     mfxExtSurfaceVulkanImg2DExportDescription::requiredUsage is added to it. mfxSurfaceVulkanImg2D::usage
     reports the usage the image was actually created with, and the application should rely on it rather than
     on this list;
   - with MFX_SURFACE_FLAG_EXPORT_SHARED the image aliases the runtime's frame, which the runtime may still
     read, for example as a reference frame. The image must not be written, whatever usage it reports, and it
     must stay in the hand-over layout from the acquire through its use to the release, as a layout
     transition may write to the image memory. An application that needs another layout requests
     MFX_SURFACE_FLAG_EXPORT_COPY alone; when both flags are set, a shared export is tried first;
   - the frame must be synchronized (mfxFrameSurfaceInterface::Synchronize or MFXVideoCORE_SyncOperation)
     before it is exported, as before any other access to an output frame; Export does not wait for pending
     decode or VPP work. The image then already holds the frame when Export returns: no further wait for oneVPL
     work is needed, but the image still has to be acquired from the runtime family, as described next, before
     it is accessed.
     It is created with initialLayout VK_IMAGE_LAYOUT_UNDEFINED, as Vulkan requires for external memory, but
     the runtime family hands it over in the hand-over layout: the first barrier acquires the image from the
     runtime family and must use the hand-over layout as old layout; a transition from
     VK_IMAGE_LAYOUT_UNDEFINED is allowed to discard the content;
   - before the exported surface is released, all Vulkan work accessing the image must be complete and the
     image released back to the runtime family in the hand-over layout. Releasing the surface destroys the
     VkImage and its memory and, for MFX_SURFACE_FLAG_EXPORT_SHARED, lets the runtime reuse the frame.

   Imported images (mfxMemoryInterface::ImportFrameSurface):
   - SurfaceInterface.Header.StructSize must be sizeof(mfxSurfaceVulkanImg2D); other sizes are rejected, so
     code that fills the structure must be compiled with this version of the header;
   - the format must follow the table above for the FourCC of the frame;
   - the application sets mfxSurfaceVulkanImg2D::tiling to the tiling image2D was created with. Accepted are
     VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, with a DRM format modifier the media driver can import, and
     VK_IMAGE_TILING_LINEAR, imported as DRM_FORMAT_MOD_LINEAR. VK_IMAGE_TILING_OPTIMAL and other values are
     rejected, as the memory layout of such an image cannot be described to the media driver. Vulkan provides no
     query for the tiling of an image, so a value that differs from the actual tiling results in invalid Vulkan
     usage;
   - the image must be created with VkExternalMemoryImageCreateInfo including
     VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, and without VK_IMAGE_CREATE_DISJOINT_BIT;
   - image2DMemory must be allocated with VkExportMemoryAllocateInfo including
     VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT. It must be a dedicated allocation
     (VkMemoryDedicatedAllocateInfo) whenever Vulkan requires one, i.e. when
     VkMemoryDedicatedRequirements::requiresDedicatedAllocation is set for the image or the handle type reports
     VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT; the runtime cannot check this. The allocation must not be
     larger than UINT32_MAX bytes, as VA-API describes the buffer size with 32 bits;
   - the image must be bound at the start of image2DMemory (see memoryOffset), and its first plane must start at
     byte 0 of the memory: vkGetImageSubresourceLayout must report offset 0 for plane 0 (memory plane 0 with
     VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT). The media driver derives the frame geometry from the plane
     offsets assuming the first plane starts the buffer. Images that break this rule are rejected;
   - only mip level 0 and array layer 0 of the image are shared;
   - the frame size is mfxFrameInfo::Width and Height of the frame the image is imported into. A shared import
     (MFX_SURFACE_FLAG_IMPORT_SHARED or the default flags) needs an image of at least the frame size in both
     dimensions; the runtime uses its top-left corner. A copy import (MFX_SURFACE_FLAG_IMPORT_COPY) needs an
     image of at most the frame size in both dimensions; the image is copied to the top-left corner of the frame,
     and the content of the frame outside the copied area is undefined. When both flags are set, a shared
     import is tried first;
   - before ImportFrameSurface is called, all Vulkan work accessing the image must be complete (for example
     waited for with a fence), and the image must be in the hand-over layout and released to the runtime
     family; the application sets handoverLayout and handoverQueueFamily to these values, other values are
     rejected;
   - when the application may access the image again depends on the import type the runtime reports in
     mfxSurfaceHeader::SurfaceFlags:
     - MFX_SURFACE_FLAG_IMPORT_COPY: as soon as ImportFrameSurface has returned, the runtime has finished reading
       the image by then;
     - MFX_SURFACE_FLAG_IMPORT_SHARED: the runtime accesses the image directly for as long as it uses the
       surface, which can last beyond the operation the surface was passed to: encoders and VPP may keep inputs,
       for example for look-ahead, and decoders keep outputs as reference frames. Until
       mfxFrameSurface1::Data.Locked is 0, the application must not write to the image, transition it to another
       layout or free it. Once the operation has been synchronized, it may read a decode or VPP output before
       that, as follows:
       - acquire the image from the runtime family, with the hand-over layout as both old and new layout, read
         it, and release it back to the runtime family in the hand-over layout;
       - the release must have completed (for example waited for with a fence) before the surface is passed to
         the runtime again;
       - meanwhile the runtime may keep reading the image, for example as a reference frame. This is allowed
         because neither side writes to it.
     In both cases the application then acquires the image back from the runtime family with the hand-over
     layout as old layout to keep the content.
     If ImportFrameSurface fails, the runtime no longer accesses the image when it returns, whether the call
     was rejected before any work or failed after a copy started, and it has not changed the image's layout or
     ownership. The application acquires the image back as after a copy import.

   On Windows the image is backed by a D3D11 texture. The hand-over with the runtime is not fully defined on
   Windows yet; the following describes the current behaviour.

   Exported images (mfxFrameSurfaceInterface::Export):
   - tiling is VK_IMAGE_TILING_OPTIMAL, the usage is reported in mfxSurfaceVulkanImg2D::usage;
   - as on Linux, the frame must be synchronized before it is exported; Export does not wait for pending decode
     or VPP work. With MFX_SURFACE_FLAG_EXPORT_COPY the copy has completed when Export returns;
   - the image is created on the shared D3D11 texture of the frame, or of a copy of it, and has not been used in
     Vulkan before: handoverLayout is VK_IMAGE_LAYOUT_UNDEFINED and handoverQueueFamily VK_QUEUE_FAMILY_IGNORED.
     Vulkan allows a transition from VK_IMAGE_LAYOUT_UNDEFINED to discard the content, so the API does not
     guarantee yet that the frame content is preserved across the application's first barrier;
   - a shared export (MFX_SURFACE_FLAG_EXPORT_SHARED) aliases the runtime's frame, which the runtime may still
     use, for example as a reference frame, and the image has to be transitioned from
     VK_IMAGE_LAYOUT_UNDEFINED before it is used. An application that must not affect the runtime's frame
     requests MFX_SURFACE_FLAG_EXPORT_COPY alone; when both flags are set, a shared export is tried first;
   - when the texture has a keyed mutex (D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX), the runtime holds it while the
     surface is exported, so it does not access the frame meanwhile; the application does not use the keyed
     mutex;
   - before the exported surface is released, all Vulkan work accessing the image must be complete. Releasing
     the surface destroys the VkImage and its memory and, for MFX_SURFACE_FLAG_EXPORT_SHARED, lets the runtime
     reuse the frame.

   Imported images (mfxMemoryInterface::ImportFrameSurface), copy only:
   - SurfaceInterface.Header.StructSize must be sizeof(mfxSurfaceVulkanImg2D); other sizes are rejected;
   - MFX_SURFACE_FLAG_IMPORT_COPY must be set, a shared import is not supported. The image must be at least the
     frame size in both dimensions, and the runtime copies an area of the frame size from its top-left corner;
   - the components a copy import is available for are those that MFX_IMPLCAPS_SURFACE_TYPES reports with
     MFX_SURFACE_FLAG_IMPORT_COPY for MFX_SURFACE_TYPE_VULKAN_IMG2D;
   - the runtime reads image2D with vkCmdCopyImage in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: the image must have
     VK_IMAGE_USAGE_TRANSFER_SRC_BIT, be single-sampled (VK_SAMPLE_COUNT_1_BIT) and be in that layout, given in
     handoverLayout. handoverQueueFamily must be VK_QUEUE_FAMILY_IGNORED. Only mip level 0 and array layer 0
     are read;
   - the copy is submitted to queue 0 of the lowest indexed queue family with VK_QUEUE_GRAPHICS_BIT of the
     device, which the runtime retrieves with vkGetDeviceQueue. The application must have created that queue
     with VkDeviceQueueCreateInfo::flags 0, and must not use it during ImportFrameSurface, as Vulkan requires
     queue access to be externally synchronized;
   - image2D must be accessible from that queue family: an image created with VK_SHARING_MODE_EXCLUSIVE and
     last used on another family must have been transferred to it (released on the other family and acquired
     on this one); an image created with VK_SHARING_MODE_CONCURRENT must list it in pQueueFamilyIndices;
   - all Vulkan work on the image must be complete before ImportFrameSurface is called; the copy has completed
     when it returns. This also holds when ImportFrameSurface fails, whether the call was rejected before any
     work or failed after the copy started, and the runtime never changes the layout of image2D, so the
     application may use the image again as soon as the call returns.
*/
typedef struct {
    mfxSurfaceInterface SurfaceInterface;

    mfxHDL instance;                            /*!< Object of type VkInstance (Vulkan instance). */
    mfxHDL physicalDevice;                      /*!< Object of type VkPhysicalDevice (Vulkan physical device). */
    mfxHDL device;                              /*!< Object of type VkDevice (Vulkan device). */

    mfxHDL image2D;                             /*!< Object of type VkImage (Vulkan 2D images). */
    mfxHDL image2DMemory;                       /*!< Object of type VkDeviceMemory (Vulkan device memory). */

    mfxU64 memoryOffset;                        /*!< VkBindImageMemoryInfo::memoryOffset of image2D in image2DMemory.
                                                     Import (input): must be 0, the image has to be bound at the start of
                                                     image2DMemory; other values are rejected. Reserved for future use with
                                                     suballocated images.
                                                     Export (output): always 0. */
    mfxU32 format;                              /*!< VkFormat of image2D, see the format table above.
                                                     Import (input): must correspond to the FourCC of the frame; other values,
                                                     including 0 (VK_FORMAT_UNDEFINED), are rejected.
                                                     Export (output): the format of the frame. */
    mfxU32 width;                               /*!< VkImageCreateInfo::extent.width of image2D.
                                                     Import (input): checked against the frame size as described above; 0 is
                                                     rejected.
                                                     Export (output): the width image2D was created with; it can be
                                                     larger than the frame width. */
    mfxU32 height;                              /*!< VkImageCreateInfo::extent.height of image2D. Same rules as width. */
    mfxU32 tiling;                              /*!< VkImageTiling image2D was created with.
                                                     Note that 0 is VK_IMAGE_TILING_OPTIMAL, not "unset".
                                                     Import (input): Linux accepts VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT and
                                                     VK_IMAGE_TILING_LINEAR; other values, including 0, are rejected. Windows
                                                     does not check it.
                                                     Export (output): Linux: VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT.
                                                     Windows: VK_IMAGE_TILING_OPTIMAL. */
    mfxU32 usage;                               /*!< VkImageUsageFlags the image was created with.
                                                     Import (input): the usage the application created image2D with. It is
                                                     informational, the runtime does not check it; 0 is accepted. A Windows copy
                                                     import reads image2D with vkCmdCopyImage, which requires
                                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT.
                                                     Export (output): the actual usage, i.e. the default usage plus
                                                     mfxExtSurfaceVulkanImg2DExportDescription::requiredUsage. */
    mfxU32 createFlags;                         /*!< VkImageCreateFlags the image was created with; 0 means no flags.
                                                     Import (input): Linux rejects VK_IMAGE_CREATE_DISJOINT_BIT; Windows does
                                                     not check it.
                                                     Export (output): 0. */

    mfxU32 handoverLayout;                      /*!< VkImageLayout of image2D at hand-over between the application and the runtime.
                                                     Note that 0 is VK_IMAGE_LAYOUT_UNDEFINED, not "unset".
                                                     Import (input): layout the application left the image in.
                                                     Export (output): layout the runtime hands the image over in.
                                                     Linux: VK_IMAGE_LAYOUT_GENERAL; other values are rejected on import.
                                                     Windows: VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL on import, other values are
                                                     rejected; VK_IMAGE_LAYOUT_UNDEFINED on export, the content is not
                                                     guaranteed yet to be preserved (see the Windows notes above). */
    mfxU32 handoverQueueFamily;                 /*!< Queue family index standing for the runtime in the queue family ownership transfer
                                                     at hand-over. Note that 0 is queue family 0, not "unset".
                                                     Import (input): the dstQueueFamilyIndex the application released image2D to before
                                                     ImportFrameSurface.
                                                     Export (output): the srcQueueFamilyIndex the application acquires image2D from, and the
                                                     dstQueueFamilyIndex it releases image2D back to before releasing the surface.
                                                     Linux: VK_QUEUE_FAMILY_FOREIGN_EXT, as the media driver is outside Vulkan; other values
                                                     are rejected on import.
                                                     Windows: VK_QUEUE_FAMILY_IGNORED, no ownership transfer. On export of a texture
                                                     with a keyed mutex, the runtime holds the mutex while the surface is exported;
                                                     the application does not use it. */

    mfxU32 queueFamilyIndex;                    /*!< Export (output), the queue family the application works with:
                                                     - device created by the runtime (no mfxExtSurfaceVulkanImg2DExportDescription): the family
                                                       of the only queue it created, i.e. VkDeviceQueueCreateInfo::queueFamilyIndex. The
                                                       application uses it for its command pool and, on Linux, as its side of the ownership
                                                       transfer;
                                                     - application device: VK_QUEUE_FAMILY_IGNORED, as the runtime has no queue on it. The
                                                       application uses the family of its own queue instead, for its command pool and, on
                                                       Linux, as its side of the ownership transfer.
                                                     Ignored on import. */
    mfxU32 queueIndex;                          /*!< Export output, together with queueFamilyIndex: the queue index for vkGetDeviceQueue().
                                                     0 when queueFamilyIndex is VK_QUEUE_FAMILY_IGNORED. Ignored on import. */

    mfxU32 apiVersion;                          /*!< Vulkan core version usable on device: the smaller of the instance's effective
                                                     API version (1.0 if VkApplicationInfo is omitted or its apiVersion is 0) and
                                                     VkPhysicalDeviceProperties::apiVersion of physicalDevice.
                                                     Import (input): declared by the application, 0 means "not declared" and skips
                                                     the version check.
                                                     Export (output): for a device created by the runtime, its version; for an
                                                     application device, the value it declared, possibly 0. */

    mfxU32 enabledExtensionCount;               /*!< VkDeviceCreateInfo::enabledExtensionCount. Import (input): 0 means "not declared"
                                                     and skips the extension check. Export (output): as for apiVersion. */
    const mfxChar* const* ppEnabledExtensionNames; /*!< VkDeviceCreateInfo::ppEnabledExtensionNames, enabledExtensionCount entries.
                                                        Import (input): read only during ImportFrameSurface, the application may free
                                                        it once the call returns.
                                                        Export (output): owned by the runtime, valid until the exported surface is
                                                        released; the application must not modify or free it. */

    mfxHDL reserved[8];                         /*!< Reserved for future expansion; must be zero. Set to zero by the runtime on export. */
} mfxSurfaceVulkanImg2D;
MFX_PACK_END()

/*! The mfxSurfaceComponent enumerator specifies the internal surface pool to use when importing surfaces. */
typedef enum {
    MFX_SURFACE_COMPONENT_UNKNOWN     = 0,      /*!< Unknown surface component. */

    MFX_SURFACE_COMPONENT_ENCODE      = 1,      /*!< Shared surface for encoding. */
    MFX_SURFACE_COMPONENT_DECODE      = 2,      /*!< Shared surface for decoding. */
    MFX_SURFACE_COMPONENT_VPP_INPUT   = 3,      /*!< Shared surface for VPP input. */
    MFX_SURFACE_COMPONENT_VPP_OUTPUT  = 4,      /*!< Shared surface for VPP output. */
} mfxSurfaceComponent;

/*! The current version of mfxSurfaceTypesSupported structure. */
#define MFX_SURFACETYPESSUPPORTED_VERSION MFX_STRUCT_VERSION(1, 0)

MFX_PACK_BEGIN_STRUCT_W_PTR()
/*! This structure describes the supported surface types and modes. */
typedef struct {
    mfxStructVersion Version;                       /*!< Version of the structure. */

    mfxU16 NumSurfaceTypes;                         /*!< Number of supported surface types. */
    struct surftype {
        mfxSurfaceType SurfaceType;                 /*!< Supported surface type. */
        mfxU32         reserved[6];                 /*!< Reserved for future use. */
        mfxU16         NumSurfaceComponents;        /*!< Number of supported surface components. */
        struct surfcomp {
            mfxSurfaceComponent SurfaceComponent;   /*!< Supported surface component. */
            mfxU32              SurfaceFlags;       /*!< Supported surface flags for this component (may be OR'd). */
            mfxU32              reserved[7];        /*!< Reserved for future use. */
        } *SurfaceComponents;
    } *SurfaceTypes;

    mfxU32   reserved[4];                           /*!< Reserved for future use. */
} mfxSurfaceTypesSupported;
MFX_PACK_END()

#define MFX_MEMORYINTERFACE_VERSION MFX_STRUCT_VERSION(1, 1)

MFX_PACK_BEGIN_STRUCT_W_PTR()
/* Specifies memory interface. */
typedef struct mfxMemoryInterface {
    mfxHDL              Context; /*!< The context of the memory interface. User should not touch (change, set, null) this pointer. */
    mfxStructVersion    Version; /*!< The version of the structure. */

    /*!
       @brief
        Imports an application-provided surface into mfxFrameSurface1 which may be used as input for encoding or video processing.
        Some surface types, such as MFX_SURFACE_TYPE_VULKAN_IMG2D, can also be imported as decode or VPP output surfaces
        (MFX_SURFACE_COMPONENT_DECODE, MFX_SURFACE_COMPONENT_VPP_OUTPUT). MFX_IMPLCAPS_SURFACE_TYPES reports the components
        and import modes a runtime supports for each surface type; the description of the surface structure gives the details.

       @param[in]      memory_interface  Valid memory interface.
       @param[in]      surf_component    Surface component type. Required for allocating new surfaces from the appropriate pool.
       @param[in,out]  external_surface  Pointer to the mfxSurfaceXXX object describing the surface to be imported. All fields in
                                         mfxSurfaceHeader must be set by the application. mfxSurfaceHeader::SurfaceType is
                                         read by oneVPL runtime to determine which particular mfxSurfaceXXX structure is supplied.
                                         For example, if mfxSurfaceXXX::SurfaceType == MFX_SURFACE_TYPE_D3D11_TEX2D, then the handle
                                         will be interpreted as an object of type mfxSurfaceD3D11Tex2D. The application should
                                         set or clear other fields as specified in the corresponding structure description.
                                         After successful import, the value of mfxSurfaceHeader::SurfaceFlags will be replaced with the actual
                                         import type. It can be used to determine which import type (with or without copy) took place in the case
                                         of initial default setting, or if multiple import flags were OR'ed.
                                         All external sync operations on the ext_surface must be completed before calling this function.
       @param[out]     imported_surface  Pointer to a valid mfxFrameSurface1 object containing the imported frame.
                                         imported_surface may be passed as an input to Encode or VPP processing operations or,
                                         for surface types that support it (see above), as an output surface of Decode or VPP.

       @return
       MFX_ERR_NONE The function completed successfully.\n
       MFX_ERR_NULL_PTR If ext_surface or imported_surface are NULL.\n
       MFX_ERR_INVALID_HANDLE If the corresponding session was not initialized.\n
       MFX_ERR_UNSUPPORTED If surf_component is not supported for mfxSurfaceHeader::SurfaceType (MFX_SURFACE_COMPONENT_ENCODE and
                           MFX_SURFACE_COMPONENT_VPP_INPUT, plus the output components for surface types such as
                           MFX_SURFACE_TYPE_VULKAN_IMG2D; see MFX_IMPLCAPS_SURFACE_TYPES), or if mfxSurfaceHeader::SurfaceType
                           is not supported by oneVPL runtime for this operation.\n

       @since This function is available since API version 2.10.
    */

    /* For reference with Export flow please search for mfxFrameSurfaceInterface::Export. */
    mfxStatus (MFX_CDECL *ImportFrameSurface)(struct mfxMemoryInterface* memory_interface, mfxSurfaceComponent surf_component, mfxSurfaceHeader* external_surface, mfxFrameSurface1** imported_surface);

    /*!
       @brief
        Get a buffer in video memory into mfxBitstream which is used to store bitstream data for video decoding.
       @param[in]       memory_interface  Valid memory interface.
       @param[in,out]   queried_bsBuffer  Pointer to a valid mfxBitstream object. 
                                          When the call succeeds, the Data, DataOffset, DataLength, MaxLength, DataFlag of the queried_bsBuffer will be updated.

       @return
       MFX_ERR_NONE The function completed successfully. The Data, DataOffset, DataLength, MaxLength, DataFlag of the queried_bsBuffer will be updated.\n
       MFX_ERR_NOT_INITIALIZED The function is called before MFXVideoDECODE_Init.\n
       MFX_ERR_INVALID_HANDLE The input memory_interface is an invalid interface.\n
       MFX_ERR_NULL_PTR The input queried_bsBuffer is a null pointer.\n
       MFX_ERR_UNSUPPORTED The function is not supported for this codec.\n
       MFX_ERR_DEVICE_FAILED The function fails to get the bitstream buffer in video memory.\n

       @note This function should be called after MFXVideoDECODE_Init succeeds.
       The bitstream buffer returned in queried_bsBuffer will be managed by the runtime and has been mapped for CPU access. The application does not need to allocate or delete memory for this buffer.
       It will be allocated by runtime when the codec supports this function. It will be released automatically when the corresponding DecodeFrameAsync succeeds.
       The mfxBitstream::Data will be reset to nullptr by DecodeFrameAsync when the buffer is released internally.
       The MFX_BITSTREAM_IN_VIDEO_MEMORY bit of mfxBitstream::DataFlag will be set if this function succeeds, indicating the bitstream buffer is in video memory.
       It is required for app to ensure the bitstream is a single complete frame (set the MFX_BITSTREAM_COMPLETE_FRAME of queried_bsBuffer->DataFlag) when using this function.
       If the bitstream is not a complete frame, the mfxFrameData::Corrupted of the output surface will be set with MFX_CORRUPTION_MAJOR or MFX_CORRUPTION_MINOR according to the hardware decoding status.

       @since This function is available since API version 2.17.
    */
    mfxStatus (MFX_CDECL* GetBitstreamBuffer)(struct mfxMemoryInterface* memory_interface, mfxBitstream* queried_bsBuffer);
    mfxHDL     reserved[15];
} mfxMemoryInterface;
MFX_PACK_END()

/*! Alias for returning interface of type mfxMemoryInterface. */
#define MFXGetMemoryInterface(session, piface)  MFXVideoCORE_GetHandle((session), MFX_HANDLE_MEMORY_INTERFACE, (mfxHDL *)(piface))

#endif

#ifdef __cplusplus
} // extern "C"
#endif

#endif
