#pragma once

#include "Unity/IUnityGraphics.h"

#include <stddef.h>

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

	// Single-stream texture modification interface (implemented by all backends)
	virtual void* BeginModifyTexture(void* textureHandle, int textureWidth, int textureHeight, int* outRowPitch) = 0;
	virtual void EndModifyTexture(void* textureHandle, int textureWidth, int textureHeight, int rowPitch, void* dataPtr) = 0;

	// Multi-stream texture modification interface with safe abort support.
	// Backends with per-stream command lists/upload buffers (e.g. D3D12) override these.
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
