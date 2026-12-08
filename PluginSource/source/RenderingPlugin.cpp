// Example low level rendering Unity plugin
#include "RenderingPluginInterface.h"

#include "PlatformBase.h"
#include "RenderAPI.h"

#include <assert.h>
#include <math.h>
#include <vector>


#include "FrameQueue.h"
#include "PluginLog.h"
#include <chrono>
#include <cstring>
#include <mutex>

static float g_Time;

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetTimeFromUnity (float t) { g_Time = t; }



// --------------------------------------------------------------------------
// SetTextureFromUnity, an example function we export which is called by one of the scripts.

struct RegisteredTexture { void* handle; void* uvHandle; int width; int height; bool isNV12; };
static RegisteredTexture g_StreamTextures[INSTA360_STREAM_COUNT]{};
static std::mutex g_TextureMutex;

void UNITY_INTERFACE_API SetStreamTextureFromUnity(int index, void* handle, int w, int h)
{
    if (index < 0 || index >= INSTA360_STREAM_COUNT) return;
    std::lock_guard<std::mutex> lock(g_TextureMutex);
    g_StreamTextures[index] = handle && w > 0 && h > 0 ? RegisteredTexture{handle, nullptr, w, h, false} : RegisteredTexture{};
}

void UNITY_INTERFACE_API SetStreamNV12TexturesFromUnity(int index, void* yHandle, void* uvHandle, int w, int h)
{
    if (index < 0 || index >= INSTA360_STREAM_COUNT) return;
    std::lock_guard<std::mutex> lock(g_TextureMutex);
    g_StreamTextures[index] = yHandle && uvHandle && w > 0 && h > 0 ? RegisteredTexture{yHandle, uvHandle, w, h, true} : RegisteredTexture{};
}

void UNITY_INTERFACE_API SetTextureFromUnity(void* handle, int w, int h)
{
    SetStreamTextureFromUnity(0, handle, w, h);
}

void UNITY_INTERFACE_API SetTexture2FromUnity(void* handle, int w, int h)
{
    SetStreamTextureFromUnity(1, handle, w, h);
}

static void* g_VertexBufferHandle = NULL;
static int g_VertexBufferVertexCount;

struct MeshVertex
{
	float pos[3];
	float normal[3];
	float color[4];
	float uv[2];
};
static std::vector<MeshVertex> g_VertexSource;


extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API SetMeshBuffersFromUnity(void* vertexBufferHandle, int vertexCount, float* sourceVertices, float* sourceNormals, float* sourceUV)
{
	// A script calls this at initialization time; just remember the pointer here.
	// Will update buffer data each frame from the plugin rendering event (buffer update
	// needs to happen on the rendering thread).
	g_VertexBufferHandle = vertexBufferHandle;
	g_VertexBufferVertexCount = vertexCount;

	// The script also passes original source mesh data. The reason is that the vertex buffer we'll be modifying
	// will be marked as "dynamic", and on many platforms this means we can only write into it, but not read its previous
	// contents. In this example we're not creating meshes from scratch, but are just altering original mesh data --
	// so remember it. The script just passes pointers to regular C# array contents.
	g_VertexSource.resize(vertexCount);
	for (int i = 0; i < vertexCount; ++i)
	{
		MeshVertex& v = g_VertexSource[i];
		v.pos[0] = sourceVertices[0];
		v.pos[1] = sourceVertices[1];
		v.pos[2] = sourceVertices[2];
		v.normal[0] = sourceNormals[0];
		v.normal[1] = sourceNormals[1];
		v.normal[2] = sourceNormals[2];
		v.uv[0] = sourceUV[0];
		v.uv[1] = sourceUV[1];
		sourceVertices += 3;
		sourceNormals += 3;
		sourceUV += 2;
	}
}


// --------------------------------------------------------------------------
// UnitySetInterfaces

static void UNITY_INTERFACE_API OnGraphicsDeviceEvent(UnityGfxDeviceEventType eventType);

static IUnityInterfaces* s_UnityInterfaces = NULL;
static IUnityGraphics* s_Graphics = NULL;

//static IUnityInterfaces* s_UnityInterfaces2 = NULL;
//static IUnityGraphics* s_Graphics2 = NULL;

extern "C" void	UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces* unityInterfaces)
{
	s_UnityInterfaces = unityInterfaces;
	s_Graphics = s_UnityInterfaces->Get<IUnityGraphics>();
	s_Graphics->RegisterDeviceEventCallback(OnGraphicsDeviceEvent);

#if SUPPORT_VULKAN
	if (s_Graphics->GetRenderer() == kUnityGfxRendererNull)
	{
		extern void RenderAPI_Vulkan_OnPluginLoad(IUnityInterfaces*);
		RenderAPI_Vulkan_OnPluginLoad(unityInterfaces);
	}
#endif // SUPPORT_VULKAN

	// Run OnGraphicsDeviceEvent(initialize) manually on plugin load
	OnGraphicsDeviceEvent(kUnityGfxDeviceEventInitialize);
}

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API UnityPluginUnload()
{
	if (s_Graphics) s_Graphics->UnregisterDeviceEventCallback(OnGraphicsDeviceEvent);
    OnGraphicsDeviceEvent(kUnityGfxDeviceEventShutdown);
    s_Graphics = nullptr;
    s_UnityInterfaces = nullptr;
}

#if UNITY_WEBGL
typedef void	(UNITY_INTERFACE_API * PluginLoadFunc)(IUnityInterfaces* unityInterfaces);
typedef void	(UNITY_INTERFACE_API * PluginUnloadFunc)();

extern "C" void	UnityRegisterRenderingPlugin(PluginLoadFunc loadPlugin, PluginUnloadFunc unloadPlugin);

extern "C" void UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API RegisterPlugin()
{
	UnityRegisterRenderingPlugin(UnityPluginLoad, UnityPluginUnload);
}
#endif

// --------------------------------------------------------------------------
// GraphicsDeviceEvent


static RenderAPI* s_CurrentAPI = NULL;
static UnityGfxRenderer s_DeviceType = kUnityGfxRendererNull;
static std::mutex g_ApiMutex;

//static RenderAPI* s_CurrentAPI2 = NULL; // To prevent from bottle neck when Updating Textures only with one RenderAPIz
//static UnityGfxRenderer s_DeviceType2 = kUnityGfxRendererNull;


void ReleaseCompletedRenderUploads(bool retirePending)
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
    if (s_CurrentAPI) s_CurrentAPI->ReleaseCompletedUploads(retirePending);
}

static void UNITY_INTERFACE_API OnGraphicsDeviceEvent(UnityGfxDeviceEventType eventType)
{
    if (eventType == kUnityGfxDeviceEventShutdown)
    {
        SetSharedD3D12Device(nullptr);
        ShutdownInsta360Plugin();
        {
            std::lock_guard<std::mutex> lock(g_TextureMutex);
            for (auto& texture : g_StreamTextures) texture = {};
        }
        RenderAPI* api;
        {
            std::lock_guard<std::mutex> lock(g_ApiMutex);
            api = s_CurrentAPI;
            s_CurrentAPI = NULL;
            s_DeviceType = kUnityGfxRendererNull;
        }
        if (api)
        {
            api->ProcessDeviceEvent(eventType, s_UnityInterfaces);
            delete api;
        }
        return;
    }

    std::lock_guard<std::mutex> lock(g_ApiMutex);
    if (eventType == kUnityGfxDeviceEventInitialize)
    {
        assert(s_CurrentAPI == NULL);
        s_DeviceType = s_Graphics->GetRenderer();
        s_CurrentAPI = CreateRenderAPI(s_DeviceType);
    }
    if (s_CurrentAPI) s_CurrentAPI->ProcessDeviceEvent(eventType, s_UnityInterfaces);
}

static void UpdateStreamTexture(int index)
{
    std::unique_lock<std::mutex> apiLock(g_ApiMutex);
    if (!s_CurrentAPI) return;
    std::unique_lock<std::mutex> textureLock(g_TextureMutex);
    const auto texture = g_StreamTextures[index];
    if (!texture.handle || (texture.isNV12 && !texture.uvHandle) || texture.width <= 0 || texture.height <= 0) return;
    if (s_CurrentAPI->IsStreamUploadPending(index)) return;
    auto* queue = GetStreamFrameQueue(index);
    uint64_t generation;
    auto frame = queue ? queue->TryPopLatest(&generation) : nullptr;
    if (!frame) return;
    if (frame->format != (texture.isNV12 ? INSTA360_FMT_NV12 : INSTA360_FMT_RGBA) || texture.width != frame->width || texture.height != frame->height)
    {
        textureLock.unlock();
        apiLock.unlock();
        using Clock = std::chrono::steady_clock;
        static Clock::time_point nextWarning[INSTA360_STREAM_COUNT];
        auto now = Clock::now();
        if (now >= nextWarning[index])
        {
            nextWarning[index] = now + std::chrono::seconds(2);
            LogMessage(INSTA360_LOG_WARNING, "Stream %d needs a %dx%d %s texture", index, frame->width, frame->height, frame->format == INSTA360_FMT_NV12 ? "NV12" : "RGBA");
        }
        queue->Recycle(std::move(frame));
        return;
    }
    if (texture.isNV12)
    {
        if (frame->isGpuFrame)
        {
            if (!IsStreamRenderCopyDisabled(index))
            {
                const auto result = s_CurrentAPI->CopyD3D12NV12TextureForStream(
                    index, frame->gpuTexture, frame->gpuUvTexture, frame->gpuSubresourceIndex, frame->gpuSyncFence,
                    frame->gpuSyncFenceValue, frame->gpuFrameOwner,
                    texture.handle, texture.uvHandle, texture.width, texture.height);
                if (result == RenderAPI::CopyResult::Submitted)
                    NotifyFrameRendered(index, true);
                else if (result == RenderAPI::CopyResult::Failed)
                    DisableStreamRenderCopy(index);
                else
                {
                    queue->RetryLatest(std::move(frame), generation);
                    return;
                }
            }
            queue->Recycle(std::move(frame));
            return;
        }
        if (frame->uvWidth == frame->width / 2 + frame->width % 2 &&
            frame->uvHeight == frame->height / 2 + frame->height % 2 &&
            frame->yStride >= frame->width && frame->uvStride / 2 >= frame->uvWidth &&
            frame->yData.size() / frame->height >= size_t(frame->yStride) &&
            frame->uvData.size() / frame->uvHeight >= size_t(frame->uvStride) &&
            s_CurrentAPI->UploadNV12TextureForStream(index, texture.handle, texture.uvHandle, texture.width, texture.height,
                frame->yData.data(), frame->yStride, frame->uvData.data(), frame->uvStride))
            NotifyFrameRendered(index);
        queue->Recycle(std::move(frame));
        return;
    }
    int pitch = 0;
    auto* dst = static_cast<unsigned char*>(s_CurrentAPI->BeginModifyTextureForStream(index, texture.handle, texture.width, texture.height, &pitch));
    if (dst)
    {
        const size_t rowBytes = size_t(texture.width) * 4;
        if (pitch <= 0 || frame->stride <= 0 || size_t(pitch) < rowBytes || size_t(frame->stride) < rowBytes ||
            frame->rgbaData.size() / frame->height < size_t(frame->stride))
            s_CurrentAPI->AbortModifyTextureForStream(index, texture.handle, dst);
        else
        {
            if (pitch == frame->stride && size_t(pitch) == rowBytes)
                std::memcpy(dst, frame->rgbaData.data(), rowBytes * texture.height);
            else
                for (int y = 0; y < texture.height; ++y)
                    std::memcpy(dst + size_t(y) * pitch, frame->rgbaData.data() + size_t(y) * frame->stride, rowBytes);
            if (s_CurrentAPI->EndModifyTextureForStream(index, texture.handle, texture.width, texture.height, pitch, dst))
                NotifyFrameRendered(index);
        }
    }
    queue->Recycle(std::move(frame));
}

static void UNITY_INTERFACE_API OnRenderEvent(int eventID)
{
    if (eventID == 1)
    {
        ReleaseCompletedRenderUploads();
        for (int i = 0; i < INSTA360_STREAM_COUNT; ++i) UpdateStreamTexture(i);
    }
}

extern "C" UnityRenderingEvent UNITY_INTERFACE_EXPORT UNITY_INTERFACE_API GetRenderEventFunc()
{
	return OnRenderEvent;
}

// --------------------------------------------------------------------------
// DX12 plugin specific
// --------------------------------------------------------------------------

extern "C" UNITY_INTERFACE_EXPORT void* UNITY_INTERFACE_API GetRenderTexture()
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	return s_CurrentAPI ? s_CurrentAPI->getRenderTexture() : 0;
}

extern "C" UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API SetRenderTexture(UnityRenderBuffer rb)
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	if (s_CurrentAPI) s_CurrentAPI->setRenderTextureResource(rb);
}

extern "C" UNITY_INTERFACE_EXPORT bool UNITY_INTERFACE_API IsSwapChainAvailable()
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	return s_CurrentAPI ? s_CurrentAPI->isSwapChainAvailable() : 0;
}

extern "C" UNITY_INTERFACE_EXPORT unsigned int UNITY_INTERFACE_API GetPresentFlags()
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	return s_CurrentAPI ? s_CurrentAPI->getPresentFlags() : 0;
}

extern "C" UNITY_INTERFACE_EXPORT unsigned int UNITY_INTERFACE_API GetSyncInterval()
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	return s_CurrentAPI ? s_CurrentAPI->getSyncInterval() : 0;
}

extern "C" UNITY_INTERFACE_EXPORT unsigned int UNITY_INTERFACE_API GetBackBufferWidth()
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	return s_CurrentAPI ? s_CurrentAPI->getBackbufferWidth() : 0;
}

extern "C" UNITY_INTERFACE_EXPORT unsigned int UNITY_INTERFACE_API GetBackBufferHeight()
{
    std::lock_guard<std::mutex> lock(g_ApiMutex);
	return s_CurrentAPI ? s_CurrentAPI->getBackbufferHeight() : 0;
}
