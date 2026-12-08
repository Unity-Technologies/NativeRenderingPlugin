#pragma once

#include "Unity/IUnityGraphics.h"

#include <memory>
#include <stddef.h>
#include <stdint.h>

struct IUnityInterfaces;

// Graphics abstraction layer for the Unity native rendering plugin.
// Implementations live in RenderAPI_D3D12.cpp, RenderAPI_D3D11.cpp, etc.
class RenderAPI
{
public:
	virtual ~RenderAPI() { }

	// Process general event like initialization, shutdown, device loss/reset etc.
	virtual void ProcessDeviceEvent(UnityGfxDeviceEventType type, IUnityInterfaces* interfaces) = 0;

	// Is the API using "reversed" (1.0 at near plane, 0.0 at far plane) depth buffer?
	virtual bool GetUsesReverseZ() = 0;

	// Sample geometry draw (kept for compatibility with sample backends)
	virtual void DrawSimpleTriangles(const float worldMatrix[16], int triangleCount, const void* verticesFloat3Byte4) = 0;

	// Single-stream RGBA texture modification interface (implemented by all backends)
	virtual void* BeginModifyTexture(void* textureHandle, int textureWidth, int textureHeight, int* outRowPitch) = 0;
	virtual void EndModifyTexture(void* textureHandle, int textureWidth, int textureHeight, int rowPitch, void* dataPtr) = 0;

	// Multi-stream RGBA texture modification interface with safe abort support.
	virtual void* BeginModifyTextureForStream(int /*streamIndex*/, void* textureHandle, int textureWidth, int textureHeight, int* outRowPitch)
	{
		return BeginModifyTexture(textureHandle, textureWidth, textureHeight, outRowPitch);
	}
	virtual bool EndModifyTextureForStream(int /*streamIndex*/, void* textureHandle, int textureWidth, int textureHeight, int rowPitch, void* dataPtr)
	{
		EndModifyTexture(textureHandle, textureWidth, textureHeight, rowPitch, dataPtr);
		return true;
	}
	virtual void AbortModifyTextureForStream(int /*streamIndex*/, void* /*textureHandle*/, void* /*dataPtr*/)
	{
	}

	// Multi-stream dual-plane NV12 CPU-to-GPU upload (Y = R8_UNORM, UV = R8G8_UNORM).
	virtual bool UploadNV12TextureForStream(
		int /*streamIndex*/,
		void* /*yTextureHandle*/,
		void* /*uvTextureHandle*/,
		int /*width*/,
		int /*height*/,
		const uint8_t* /*yData*/,
		int /*yStride*/,
		const uint8_t* /*uvData*/,
		int /*uvStride*/)
	{
		return false;
	}

	// Zero-copy GPU-to-GPU NV12 copy from an AVD3D12VAFrame DXGI_FORMAT_NV12 texture on the shared D3D12 device
	// directly into Unity's Y (R8_UNORM) and UV (R8G8_UNORM) textures with zero CPU transfer.
	enum class CopyResult { Submitted, Pending, Failed };
	virtual CopyResult CopyD3D12NV12TextureForStream(
		int /*streamIndex*/,
		void* /*srcNv12Texture*/,
		int /*srcArraySlice*/,
		void* /*srcSyncFence*/,
		uint64_t /*srcSyncFenceValue*/,
		std::shared_ptr<void> /*frameOwner*/,
		void* /*dstYTexture*/,
		void* /*dstUVTexture*/,
		int /*width*/,
		int /*height*/)
	{
		return CopyResult::Failed;
	}

	virtual bool IsStreamUploadPending(int /*streamIndex*/) { return false; }
	virtual void ReleaseCompletedUploads(bool /*retirePending*/) {}

	// Vertex buffer modification (sample compatibility)
	virtual void* BeginModifyVertexBuffer(void* bufferHandle, size_t* outBufferSize) = 0;
	virtual void EndModifyVertexBuffer(void* bufferHandle) = 0;

	// --------------------------------------------------------------------------
	// DX12 plugin specific functions
	// --------------------------------------------------------------------------
	virtual void drawToPluginTexture() {}
	virtual void drawToRenderTexture() {}
	virtual void* getRenderTexture() { return nullptr; }
	virtual void setRenderTextureResource(UnityRenderBuffer rb) {}
	virtual bool isSwapChainAvailable() { return false; }
	virtual unsigned int getPresentFlags() { return 0; }
	virtual unsigned int getSyncInterval() { return 0; }
	virtual unsigned int getBackbufferWidth() { return 0; }
	virtual unsigned int getBackbufferHeight() { return 0; }
};

// Create a graphics API implementation instance for the given API type.
RenderAPI* CreateRenderAPI(UnityGfxRenderer apiType);
