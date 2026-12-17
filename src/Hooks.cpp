#include "Hooks.h"
#include "Weather/LocalState.h"
#if defined(SKYRIM)
#include "RE/P/Precipitation.h"
#include "RE/N/NiParticleSystem.h"
#include "RE/N/NiPSysData.h"
#include "Weather/SharedWind.h"
#include "Mcp/TestHarness.h"
#include "Mcp/McpPlayerNav.h"
#endif

#include <string>
#include <unordered_set>

#include "DeveloperSettings.h"
#include "Renderer.h"
#include "Host/Bootstrap.h"
#include "Host/D3D11On12.h"
#include "Host/HostContext.h"
#include "Host/ShaderPerf.h"
#include "Util.h"

namespace Hooks
{
	struct ID3D11Device_CreateBuffer
	{
		static HRESULT thunk(ID3D11Device* a_device, const D3D11_BUFFER_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Buffer** ppBuffer)
		{
			if (!pDesc)
				return func(a_device, pDesc, pInitialData, ppBuffer);

			if (pDesc->ByteWidth == 0)
				return func(a_device, pDesc, pInitialData, ppBuffer);

			D3D11_BUFFER_DESC desc = *pDesc;

			bool shareBuffer = (desc.Usage == D3D11_USAGE_DEFAULT && desc.CPUAccessFlags == 0);

#if defined(SKYRIM)
			shareBuffer &= (desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) || (desc.BindFlags & D3D11_BIND_INDEX_BUFFER);

			// Byte address buffers must be aligned to 4 bytes
			if (shareBuffer && (desc.BindFlags & D3D11_BIND_INDEX_BUFFER))
				desc.ByteWidth = (desc.ByteWidth + 3u) & ~3u;
#endif

			if (shareBuffer) {
				desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;
			}

			auto hr = func(a_device, &desc, pInitialData, ppBuffer);

			if (FAILED(hr)) {
				static std::atomic<int> s_bufErrCount{ 0 };
				if (s_bufErrCount.fetch_add(1) < 5) {
					const HRESULT d3d11Removed = a_device ? a_device->GetDeviceRemovedReason() : S_OK;
					const HRESULT d3d12Removed = Host::GetDevice() ? Host::GetDevice()->GetDeviceRemovedReason() : S_OK;
					logger::error(
						"ID3D11Device::CreateBuffer - Failed HR: 0x{:08X} (ByteWidth={}, Usage={}, Bind=0x{:X}, CPU=0x{:X}, OrigMisc=0x{:X}, d3d11Removed=0x{:08X}, d3d12Removed=0x{:08X})",
						static_cast<UINT>(hr), pDesc->ByteWidth, static_cast<UINT>(pDesc->Usage),
						pDesc->BindFlags, pDesc->CPUAccessFlags, pDesc->MiscFlags,
						static_cast<UINT>(d3d11Removed), static_cast<UINT>(d3d12Removed));
				}
				if (hr != DXGI_ERROR_DEVICE_REMOVED) {
					hr = func(a_device, pDesc, pInitialData, ppBuffer);
				}
			}

			return hr;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ID3D11Device_CreateTexture2D
	{
		static HRESULT thunk(ID3D11Device* a_device, const D3D11_TEXTURE2D_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Texture2D** ppTexture2D)
		{
			if (!pDesc)
				return func(a_device, pDesc, pInitialData, ppTexture2D);

			D3D11_TEXTURE2D_DESC desc = *pDesc;

			bool tryShare = (desc.Usage == D3D11_USAGE_DEFAULT && desc.CPUAccessFlags == 0);
			if (Host::D3D11On12::IsActive()) {
				tryShare = false;
			}

			if (tryShare) {
				desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;
			}

			auto hr = func(a_device, &desc, pInitialData, ppTexture2D);

			if (FAILED(hr)) {
				static std::atomic<int> s_texErrCount{ 0 };
				if (s_texErrCount.fetch_add(1) < 10) {
					const HRESULT d3d11Removed = a_device ? a_device->GetDeviceRemovedReason() : S_OK;
					const HRESULT d3d12Removed = Host::GetDevice() ? Host::GetDevice()->GetDeviceRemovedReason() : S_OK;
					logger::error(
						"ID3D11Device::CreateTexture2D - Failed HR: 0x{:08X} ({}x{}, Mips={}, Array={}, Fmt={}, Samples={}, Usage={}, Bind=0x{:X}, Misc=0x{:X}, d3d11Removed=0x{:08X}, d3d12Removed=0x{:08X})",
						static_cast<UINT>(hr), pDesc->Width, pDesc->Height, pDesc->MipLevels, pDesc->ArraySize,
						static_cast<UINT>(pDesc->Format), pDesc->SampleDesc.Count, static_cast<UINT>(pDesc->Usage),
						pDesc->BindFlags, pDesc->MiscFlags,
						static_cast<UINT>(d3d11Removed), static_cast<UINT>(d3d12Removed));
				}
				if (hr != DXGI_ERROR_DEVICE_REMOVED) {
					hr = func(a_device, pDesc, pInitialData, ppTexture2D);
				}
			}

			return hr;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BGSTerrainBlock_Load
	{
		static RE::BGSTerrainBlock* thunk(RE::BGSTerrainBlock* a_block, RE::BGSTerrainManager* a_terrainManager, /* RE::BSStream */ void* a_stream, int32_t a4, int32_t a5)
		{
			auto result = func(a_block, a_terrainManager, a_stream, a4, a5);

			if (result && result->node && result->land) {
				auto lodLevel = static_cast<std::int32_t>(result->node->GetLODLevel());
				auto key = RE::BSFixedString(Constants::ExtraData::LandLOD);
				auto extra = RE::NiIntegersExtraData::Create(key, { lodLevel });
				result->land->AddExtraData(extra);
			}

			return result;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

#if defined(SKYRIM)
	template <typename = decltype([] {}) >
	struct MemoryManager_AllocateTriShape
	{
		static RE::BSGraphics::TriShapeDX12* thunk(RE::MemoryManager* a_memoryManager, [[ maybe_unused ]] size_t size, int32_t a_alignment, bool a_alignmentRequired)
		{
			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return func(a_memoryManager, size, a_alignment, a_alignmentRequired);

			auto* triShape = func(a_memoryManager, sizeof(RE::BSGraphics::TriShapeDX12), a_alignment, a_alignmentRequired);

			if (triShape) {
				triShape->vertexBufferDX12 = nullptr;
				triShape->indexBufferDX12 = nullptr;
				triShape->ownsDX12Buffers = true;
			}

			return triShape;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGraphics_CreateTriShape
	{
		static RE::BSGraphics::TriShapeDX12* thunk(
			RE::BSGraphics::Renderer* a_renderer,
			RE::BSStream* a_bsStream,
			RE::BSGraphics::VertexDesc a_vertexDesc,
			uint16_t a_vertexCount, 
			uint32_t a_indexCount)
		{
			auto triShape = func(a_renderer, a_bsStream, a_vertexDesc, a_vertexCount, a_indexCount);

			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return triShape;

			// Share vertex buffer
			Util::CreateSharedBuffer(triShape->vertexBuffer, &triShape->vertexBufferDX12);
	
			// Share index buffer
			Util::CreateSharedBuffer(triShape->indexBuffer, &triShape->indexBufferDX12);

			return triShape;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGraphics_CreateTriShapeParticles
	{
		static RE::BSGraphics::TriShapeDX12* thunk(
			RE::BSGraphics::Renderer* a_renderer,
			uint8_t* vertexData, 
			uint32_t vertexDataSize,
			RE::BSGraphics::VertexDesc vertexDesc,
			uint16_t* indexData, 
			uint32_t numIndices)
		{
			auto triShape = func(a_renderer, vertexData, vertexDataSize, vertexDesc, indexData, numIndices);

			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return triShape;

			// Share vertex buffer
			Util::CreateSharedBuffer(triShape->vertexBuffer, &triShape->vertexBufferDX12);

			// Share index buffer
			Util::CreateSharedBuffer(triShape->indexBuffer, &triShape->indexBufferDX12);

			return triShape;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGraphics_CreateTriShapeVertex
	{
		struct IndexRenderData
		{
			ID3D11Buffer* indexBuffer;
			int32_t refCount;
		};

		static RE::BSGraphics::TriShapeDX12* thunk(
			RE::BSGraphics::Renderer* a_renderer,
			uint8_t* a_vertexData,
			uint32_t a_vertexDataSize,
			RE::BSGraphics::VertexDesc a_vertexDesc,
			IndexRenderData* a_indexRenderData)
		{
			auto triShape = func(a_renderer, a_vertexData, a_vertexDataSize, a_vertexDesc, a_indexRenderData);

			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return triShape;

			// Share vertex buffer
			Util::CreateSharedBuffer(triShape->vertexBuffer, &triShape->vertexBufferDX12);

			// The original code does 'triShape->indexBuffer = a_indexRenderData->indexBuffer' and calls 'AddRef'
			// We have no way of copying the original indexBufferDX12 here, so we just share it again
			Util::CreateSharedBuffer(triShape->indexBuffer, &triShape->indexBufferDX12);

			return triShape;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGraphics_CreateTriShapeIndex
	{
		struct VertexRenderData
		{
			ID3D11Buffer* vertexBuffer;				// 00
			ID3D11Buffer* indexBuffer;				// 08
			RE::BSGraphics::VertexDesc vertexDesc;  // 10
		};

		static RE::BSGraphics::TriShapeDX12* thunk(
			RE::BSGraphics::Renderer* a_renderer,
			VertexRenderData* a_vertexRenderData,
			RE::BSGraphics::VertexDesc vertexDesc,
			uint16_t* a_indexData,
			uint32_t a_numIndices)
		{
			auto triShape = func(a_renderer, a_vertexRenderData, vertexDesc, a_indexData, a_numIndices);

			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return triShape;

			// Share vertex buffer
			// The original function utilizes 'BSGraphics::CopyTriShapeVertices' to copy from 'VertexRenderData' into 'RE::BSGraphics::TriShape'
			// TODO: Find all sites where 'VertexRenderData' is created and extend it with DX12 buffers as well
			Util::CreateSharedBuffer(triShape->vertexBuffer, &triShape->vertexBufferDX12);

			// Share index buffer
			Util::CreateSharedBuffer(triShape->indexBuffer, &triShape->indexBufferDX12);

			return triShape;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Releases dst vertexBuffer, copies src vertexBuffer pointer and calls 'AddRef'
	// Frees dst rawVertexData, then allocates memory for src rawVertexData
	struct BSGraphics_CopyTriShapeVertices
	{
		static int32_t thunk(
			RE::BSGraphics::Renderer* a_renderer,
			BSGraphics_CreateTriShapeIndex::VertexRenderData* a_dstTriShape,
			BSGraphics_CreateTriShapeIndex::VertexRenderData* a_srcTriShape)
		{
			return func(a_renderer, a_dstTriShape, a_srcTriShape);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Re-shares the D3D11 vertex buffer of a TriShapeDX12 to D3D12 after the engine replaced it.
	void ReShareVertexBuffer(RE::BSGraphics::TriShape* triShape)
	{
		if (!triShape)
			return;

		auto triShapeDX12 = reinterpret_cast<RE::BSGraphics::TriShapeDX12*>(triShape);

		if (triShapeDX12->vertexBufferDX12) {
			triShapeDX12->vertexBufferDX12->Release();
			triShapeDX12->vertexBufferDX12 = nullptr;
		}

		Util::CreateSharedBuffer(triShapeDX12->vertexBuffer, &triShapeDX12->vertexBufferDX12);
	}

	// Blends vertex data between two non-skinned BSTriShapes (body morphs).
	// Calls CopyTriShapeVertices internally, which replaces src's vertexBuffer.
	// We must re-share the new D3D11 vertex buffer to D3D12 after the blend.
	struct BSTriShape_ApplyBodyMorph
	{
		static bool thunk(RE::BSTriShape* src, RE::BSTriShape* tgt, double weight)
		{
			auto result = func(src, tgt, weight);

			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return result;

			if (src) {
				auto geomData = Util::Adapter::GetGeometryRuntimeData(src);
				if (geomData.rendererData)
					ReShareVertexBuffer(geomData.rendererData);
			}

			return result;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Blends vertex data between two skinned BSTriShapes (body morphs) by replacing the
	// vertex buffer of every skin partition with the same new D3D11 buffer.
	// We must re-share the new D3D11 vertex buffer to D3D12 after the blend, so meshes
	// created afterwards wrap the morphed data.
	struct BSTriShape_ApplyBodyMorphSkinned
	{
		// a_partitionMask (r9d): bitmask of skin partitions to blend; the engine always passes 0xFFFFFFFF.
		static bool thunk(RE::BSTriShape* src, RE::BSTriShape* tgt, float weight, uint32_t partitionMask)
		{
			auto result = func(src, tgt, weight, partitionMask);

			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized())
				return result;

			if (src) {
				auto geomData = Util::Adapter::GetGeometryRuntimeData(src);
				if (auto* skinInstance = geomData.skinInstance) {
					const auto& skinPartition = skinInstance->skinPartition;
					if (skinPartition && skinPartition->numPartitions > 0) {
						// The renderer wraps only the first partition's buffer; all partitions
						// share the same new D3D11 buffer after the blend.
						ReShareVertexBuffer(skinPartition->partitions[0].buffData);
					}
				}
			}

			return result;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <std::derived_from<RE::BSTriShape> T>
	struct BSTriShape_Dtor
	{
		static void thunk(T* a_bsTriShape, uint8_t a_release)
		{
			Scene::GetSingleton()->GetSceneGraph()->OnDestroy(a_bsTriShape);

			func(a_bsTriShape, a_release);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Copies new float3* dynamic data to the dynamic trishape's float4* dynamic data
	struct BSDynamicTriShape_UpdateDynamicData
	{
		static void thunk(RE::BSDynamicTriShape* a_bsDynamicTriShape, float3* a_dynamicData, bool a_recalculateBounds)
		{
			func(a_bsDynamicTriShape, a_dynamicData, a_recalculateBounds);

			// Dynamic data is ready as float4* after the original function ran
			Scene::GetSingleton()->GetSceneGraph()->UpdateDynamicData(a_bsDynamicTriShape);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct TriShape_Dtor
	{
		static void thunk([[ maybe_unused ]] void* a1, RE::BSGraphics::TriShape* a_triShape)
		{
			const auto& renderer = Renderer::GetSingleton();
			if (renderer->IsVulkan() || !renderer->IsInitialized()) {
				func(a1, a_triShape);
				return;
			}

			// Legacy non-D3D11On12 bootstrap splits the engine and renderer across devices, so
			// TriShapeDX12 fields do not exist there. With D3D11On12 early init they do exist.
			if (Host::Bootstrap::IsActive() && !Host::D3D11On12::IsActive()) {
				func(a1, a_triShape);
				return;
			}

			if (a_triShape && _InterlockedExchangeAdd(&a_triShape->refCount, 0xFFFFFFFF) == 1)
			{
				auto indexBuffer = reinterpret_cast<ID3D11Buffer*>(a_triShape->indexBuffer);
				if (indexBuffer)
					indexBuffer->Release();

				auto vertexBuffer = reinterpret_cast<ID3D11Buffer*>(a_triShape->vertexBuffer);
				if (vertexBuffer)
					vertexBuffer->Release();

				Util::Adapter::DeallocateTriShapeData(a_triShape);

				if (static_cast<RE::BSGraphics::TriShapeDX12*>(a_triShape)->ownsDX12Buffers) {
					auto* triShapeDX12 = static_cast<RE::BSGraphics::TriShapeDX12*>(a_triShape);

					if (triShapeDX12->indexBufferDX12)
						triShapeDX12->indexBufferDX12->Release();

					if (triShapeDX12->vertexBufferDX12)
						triShapeDX12->vertexBufferDX12->Release();
				}

				auto* mm = RE::MemoryManager::GetSingleton();
				mm->Deallocate(a_triShape, false);
			}
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSTextureSet_SetTexture
	{
		static void thunk(RE::BSTextureSet* a_bsTextureSet, RE::BSTextureSet::Texture a_texture, RE::NiSourceTexturePtr& a_srcTexture)
		{
			func(a_bsTextureSet, a_texture, a_srcTexture);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	void NiSourceTexture_Destructor::thunk(RE::NiSourceTexture* oThis)
	{
		if (!Renderer::GetSingleton()->IsInitialized()) {
			func(oThis);
			return;
		}

		if (oThis && oThis->rendererTexture) {
			auto scene = Scene::GetSingleton();
			auto sceneGraph = scene->GetSceneGraph();
			sceneGraph->ReleaseTexture(oThis->rendererTexture);
		}

		func(oThis);
	}



	// [remake] Native precipitation also depends on the engine's mask geometry.
	// Match the verified uncull path without modifying the user's persistent cull setting.
	static bool UseNativeWeatherLists()
	{
		return RemakeWeather::nativePrecipitation.load() && Host::Bootstrap::IsActive() &&
			!DeveloperSettings::Get().cullParticles;
	}

	// [remake] Route both weather emitters before generic material and scene filters.
	static bool IsWeatherEmitter(RE::BSGeometry* geometry)
	{
#if defined(SKYRIM)
		if (!geometry) return false;
		auto* sky = RE::Sky::GetSingleton();
		auto* precipitation = sky ? sky->precip : nullptr;
		return precipitation && (geometry == precipitation->currentPrecip.get() ||
			geometry == precipitation->lastPrecip.get());
#else
		return false;
#endif
	}

	template <std::derived_from<RE::NiCullingProcess> T>
	struct NiCullingProcess_AppendVirtual
	{
		static void thunk(T* cullingProcess, RE::BSGeometry* geometry, uint32_t a_arg2)
		{
			if (geometry) {
				if (Scene::GetSingleton()->ApplyPathTracingCull() && !UseNativeWeatherLists() && !IsWeatherEmitter(geometry) &&
					Util::Culling::ShouldCull(geometry))
					return;
			}

			func(cullingProcess, geometry, a_arg2);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void BSBatchRenderer_RenderPassImmediately::thunk(RE::BSRenderPass* pass, uint32_t technique, bool alphaTest, uint32_t renderFlags)
	{
		// Step 3 of dropping CS: without Community Shaders nothing else drives CERT's frame, so the
		// render-pass hook (which runs every frame on the render thread) does it when D3D11On12 is not active.
		if (!Host::D3D11On12::IsActive()) {
			Host::Bootstrap::FrameTick();
		}

		if (Host::Bootstrap::IsActive() && Scene::GetSingleton()->IsPathTracingActive() &&
			IsWeatherEmitter(pass->geometry)) {
			const bool replaced = RemakeWeather::replacingPrecipitation.load() || DeveloperSettings::Get().cullParticles;
			static int previous = -1;
			if (previous != int(replaced)) {
				previous = int(replaced);
				logger::info("[LocalWeather] native precipitation pass={} technique={}",
					replaced ? "suppressed" : "forwarded", technique);
			}
			if (!replaced) {
				const int perfType = (pass && pass->shader) ? static_cast<int>(pass->shader->shaderType.get()) : -1;
				Host::ShaderPerf::TimePassMs(perfType, [&] { func(pass, technique, alphaTest, renderFlags); });
			}
			return;
		}

		if (!pass->shader) {
			const int perfType = (pass && pass->shader) ? static_cast<int>(pass->shader->shaderType.get()) : -1;
			Host::ShaderPerf::TimePassMs(perfType, [&] { func(pass, technique, alphaTest, renderFlags); });
			return;
		}

		const auto shaderType = pass->shader->shaderType.get();
		auto* scene = Scene::GetSingleton();

		const bool pathTracingActive = scene->IsPathTracingActive();

		// Water rendering toggle during path tracing
		if (pathTracingActive && shaderType == RE::BSShader::Type::Water)
			return;

		auto* shaderProperty = pass->shaderProperty;
		if (!shaderProperty || !shaderProperty->material) {
			const int perfType = static_cast<int>(shaderType);
			Host::ShaderPerf::TimePassMs(perfType, [&] { func(pass, technique, alphaTest, renderFlags); });
			return;
		}

		if (pathTracingActive) {
			// Cull non-effect refractive geometry during path tracing
			if (shaderType != RE::BSShader::Type::Effect && shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kRefraction))
				return;

			auto feature = shaderProperty->material->GetFeature();

			// Cull eyes since they are transparent and draw after PT is composited
			switch (feature) {
			case RE::BSShaderMaterial::Feature::kEnvironmentMap: // Some mods use this flag for eyes,
			case RE::BSShaderMaterial::Feature::kEye:
				return;
			}
		}

		// Path tracing occlusion-based culling
		if (scene->ApplyPathTracingCull() && !UseNativeWeatherLists() && pass->shader && pass->geometry)
		{
			if (Host::Bootstrap::IsActive()) {
				// Without Community Shaders the engine's frame is only the UI/particle layer for the
				// preview composite. With CullParticles=1 every scene pass is skipped (no effects, but
				// nothing can bleed through path-traced geometry). With CullParticles=0 only particle
				// and effect passes are kept for the flames - world, sky and water must stay culled,
				// because the sky pass is an opaque fullscreen draw that writes alpha=1 across the whole
				// buffer and would make the composite replace the path-traced image with the engine's.
				if (DeveloperSettings::Get().cullParticles) {
					return;
				}
				switch (shaderType) {
				case RE::BSShader::Type::Effect: {
					// Vanilla ambient glow-fill billboards (e.g. FXGlowFillRndLitDim / GlowMesh06)
					// are fake fill lights that intersect floors with a hard Z-cut when
					// kPOST_ZPREPASS_COPY is cleared. Skip them while keeping real effects/flames.
					const char* geomName = pass->geometry->name.c_str();
					const char* parentName = (pass->geometry->parent && pass->geometry->parent->name.c_str())
						? pass->geometry->parent->name.c_str()
						: "";
					if ((geomName && (std::strstr(geomName, "GlowMesh") || std::strstr(geomName, "FXGlowFill"))) ||
						(parentName && (std::strstr(parentName, "GlowMesh") || std::strstr(parentName, "FXGlowFill")))) {
						return;
					}
					break;
				}
				case RE::BSShader::Type::Particle:
					break;
				default:
					return;
				}

				// Diagnostic (waterfall bleeding through the Dragonsreach stairs): log every effect/particle
				// pass that survives the path-tracing cull, once per unique geometry name, with its Z-flags.
				// If kZBufferTest is off, no depth-buffer fix can occlude it and the pass must be culled here.
				if (shaderProperty) {
					static std::unordered_set<std::string> s_loggedPasses;
					const char* geomName = (pass->geometry && pass->geometry->name.c_str()) ? pass->geometry->name.c_str() : "";
					const char* parentName = (pass->geometry && pass->geometry->parent && pass->geometry->parent->name.c_str())
						? pass->geometry->parent->name.c_str()
						: "";
					std::string key = std::to_string(static_cast<int>(shaderType)) + "|" + geomName + "|" + parentName;
					if (s_loggedPasses.insert(key).second) {
						logger::info(
							"[Host] surviving shaderType={} pass geom='{}' parent='{}' zTest={} zWrite={} soft={} refract={} flags=0x{:016X}",
							static_cast<int>(shaderType),
							geomName, parentName,
							shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kZBufferTest),
							shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kZBufferWrite),
							shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSoftEffect),
							shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kRefraction),
							shaderProperty->flags.underlying());
					}
				}
			} else {
				switch (shaderType) {
				case RE::BSShader::Type::Sky:
				case RE::BSShader::Type::Water:
				case RE::BSShader::Type::Effect:
				case RE::BSShader::Type::Particle:
					break;
				default:
					// Utility, Lighting, DistantTree, BloodSplatter, etc.
					return;
				}
			}
		}

		const int perfType = static_cast<int>(shaderType);
		Host::ShaderPerf::TimePassMs(perfType, [&] { func(pass, technique, alphaTest, renderFlags); });
	}

	void* DrawWorld_BuildSceneLists::thunk()
	{
		Host::ShaderPerf::EndFrame();
		if (Scene::GetSingleton()->ApplyFullPathTracingCull() && !UseNativeWeatherLists())
			return nullptr;

		return func();
	}

	struct BGSTerrainBlock_Dtor
	{
		static void thunk(RE::BGSTerrainBlock* a_block)
		{
			func(a_block);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BGSObjectBlock_Load
	{
		static RE::BGSObjectBlock* thunk(RE::BGSObjectBlock* a_block, RE::BGSTerrainNode* a_terrainNode, RE::BSStream* a_stream)
		{
			auto result = func(a_block, a_terrainNode, a_stream);
			return result;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BGSObjectBlock_Dtor
	{
		static void thunk(RE::BGSObjectBlock* a_block)
		{
			return func(a_block);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSMultiStreamInstanceTriShape_AddGroup
	{
		static int64_t thunk(RE::BSMultiStreamInstanceTriShape* a_geometry, uint32_t a_instanceCount, const uint16_t* a_instanceData, int a_strideBytes, float a_boundsPadding)
		{
			Scene::GetSingleton()->GetSceneGraph()->UpdateInstancedData(
				a_geometry, a_instanceCount, a_instanceData, 2u * static_cast<uint32_t>(a_strideBytes));

			return func(a_geometry, a_instanceCount, a_instanceData, a_strideBytes, a_boundsPadding);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSMultiStreamInstanceTriShape_RemoveGroup
	{
		static int64_t thunk(RE::BSMultiStreamInstanceTriShape* a_geometry, uint32_t a_index)
		{
			if (a_geometry) {
				auto& runtimeData = a_geometry->GetMultiStreamTrishapeRuntimeData();
				if (a_index < runtimeData.instanceGroups.size()) {
					Scene::GetSingleton()->GetSceneGraph()->RemoveGrassGroup(a_geometry, runtimeData.instanceGroups[a_index]);
				}
				Scene::GetSingleton()->GetSceneGraph()->ClearInstancedData(a_geometry);
			}

			return func(a_geometry, a_index);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// SE sub_140D470B0 (REL 74603), AE sub_140E1E6C0 (REL 76335).
	// Drains the global BSTArray<BSMultiStreamInstanceTriShape::GroupAttachTask> queue (SE 524607, AE 411247)
	// on the main thread inside GrassManager::AttachGrass.
	struct BSMultiStreamInstanceTriShape_AttachQueuedGroups
	{
		static int64_t thunk()
		{
			static REL::Relocation<RE::BSTArray<RE::BSMultiStreamInstanceTriShape::GroupAttachTask>*> s_groupAttachTasks{ REL::RelocationID(524607, 411247) };

			auto* sceneGraph = Scene::GetSingleton()->GetSceneGraph();
			if (auto* tasks = s_groupAttachTasks.get()) {
				for (const auto& task : *tasks) {
					if (task.trishape && task.instanceGroup) {
						sceneGraph->AddGrassGroup(task.trishape, task.instanceGroup);
					}
				}
			}

			return func();
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

#elif defined(FALLOUT4)
	struct BSD3DResourceCreator_PoolBucket_Dtor
	{
		static void thunk(void* a_bucket)
		{
			if (a_bucket) {
				auto buffer = *reinterpret_cast<REX::W32::ID3D11Buffer**>(reinterpret_cast<uintptr_t>(a_bucket) + 288);
				if (buffer) {
					Scene::GetSingleton()->TryReleaseBuffer(buffer);
				}
			}

			func(a_bucket);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSD3DResourceCreator_CreateBufferRequested
	{
		enum class BufferType : uint32_t
		{
			Vertex = 0,
			Index = 1,
			Constant = 2,
			Byte = 3,
			Structured = 4
		};

		struct Request
		{
			RE::BSGraphics::Buffer* buffer;
			BufferType type;
			uint32_t size;
			bool isDynamic;
		};

		static void thunk(void* a_this, Request* a_request)
		{
			func(a_this, a_request);

			if (!a_request) {
				logger::info("BSD3DResourceCreator::CreateBufferRequested - Request is nullptr");
				return;
			}

			if (a_request->type != BufferType::Vertex && a_request->type != BufferType::Index)
				return;

			if (a_request->isDynamic)
				return;

			if (!a_request->buffer) {
				logger::info("BSD3DResourceCreator::CreateBufferRequested - Buffer is nullptr");
				return;
			}

			Scene::GetSingleton()->TryShareBuffer(a_request->buffer->buffer);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
#endif

	struct Main_RenderWorld_BlendedDecals
	{
		static void thunk(RE::BSShaderAccumulator* a_accumulator, std::uint32_t a_renderFlags)
		{
			func(a_accumulator, a_renderFlags);

			// The world's opaque geometry and blended decals are done: hand this frame to the path
			// tracer and composite its image into the engine's own kMAIN target, before water,
			// particles and the interface are drawn on top of it.
			Host::Bootstrap::CompositeFrameToEngine();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSImagespaceShader_DispatchComputeShader
	{
		static void thunk(void* a_shader, std::uint32_t a_threadGroupCountX, std::uint32_t a_threadGroupCountY,
			std::uint32_t a_threadGroupCountZ)
		{
			// Bootstrap mode renders the image itself, so the engine's imagespace compute passes only
			// post-process it with stale inputs (a frozen screen-space mask shows up as a "photo of
			// shadows"). Skipping them is both cheaper and more correct.
			if (Host::Bootstrap::IsActive() && DeveloperSettings::Get().skipImagespace) {
				static std::atomic<int> logged{ 0 };
				if (logged.fetch_add(1) < 10) {
					logger::info("[Host] skipping imagespace compute dispatch (shader={})", a_shader);
				}
				return;
			}
			func(a_shader, a_threadGroupCountX, a_threadGroupCountY, a_threadGroupCountZ);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

#if defined(SKYRIM)
	// [remake] Advect existing ambient particles during their simulation, never during a draw.
	struct WindParticleUpdate
	{
		static void thunk(RE::NiParticleSystem* system,float time)
		{
			const float previous=system->GetParticleSystemRuntimeData().lastUpdate;
			func(system,time);
			const float elapsed=system->GetParticleSystemRuntimeData().lastUpdate-previous;
			if (!(elapsed>0 && elapsed<0.25f)) return;
			const char* name=system->name.c_str();
			if (!name || !*name) return;
			const auto has=[name](const char* prefix) { return _strnicmp(name,prefix,strlen(prefix))==0; };
			const bool smoke=has("Smoke") || has("PSmoke") || has("PCloudSmoke");
			const bool fire=has("Flame") || has("L2_Flame") || has("PFireEmber") ||
				has("PFireballCore") || has("CandleFlame");
			if (!smoke && !fire) return;
			const auto grid=RemakeWeather::windGrid.load();
			const bool apply=grid && grid->weather.WeatherDt>0;
			auto* data=system->GetParticlesRuntimeData().particleData.get();
			if (!data) return;
			auto& particles=data->GetParticlesRuntimeData();
			auto* info=data->GetPSysRuntimeData().particleInfo;
			if (!info || !particles.positions || !particles.numVertices ||
				particles.numVertices>particles.maxNumVertices) return;
			const auto& transform=system->world;
			const bool worldSpace=system->GetParticleSystemRuntimeData().isWorldspace;
			if (!worldSpace && !(transform.scale>0.0001f)) return;
			const auto inverse=transform.rotate.Transpose();
			RE::NiPoint3 sum{},young{},old{};
            unsigned live=0;
            float minAge=1.e30f,maxAge=-1;
            const float coupling=smoke ? 0.38f : (has("CandleFlame") ? 0.008f : 0.075f);
			for (unsigned i=0;i<particles.numVertices;i++) {
				auto& pos=particles.positions[i];
				const auto& part=info[i];
				if (!(part.age>0 && part.age<=part.lifespan)) continue;
				const auto at=worldSpace ? pos : transform.translate+(transform.rotate*pos)*transform.scale;
				if (!std::isfinite(at.x+at.y+at.z)) continue;
                sum+=at;
                ++live;
                if (part.age<minAge) { minAge=part.age; young=at; }
                if (part.age>maxAge) { maxAge=part.age; old=at; }
                if (!apply) continue;
                const auto flow=grid->Sample(at.x,at.y,at.z);
				const float lift=RemakeWeather::WindGrid::Smooth(part.age/(smoke ? 0.35f : 0.14f));
				RE::NiPoint3 shift{flow.x,flow.y,0.f};
				shift=shift*(70.f*coupling*lift*std::min(elapsed,part.age));
				if (!worldSpace) shift=(inverse*shift)*(1.f/transform.scale);
				pos+=shift;
			}
			if (live) {
                const auto c=sum*(1.f/live),span=old-young;
                Harness::Publish({reinterpret_cast<uintptr_t>(system),Harness::Now(),smoke,live,
                    c.x,c.y,c.z,span.x,span.y,span.z,maxAge-minAge});
            }
            if (!apply) return;
            (smoke ? RemakeWeather::smokeSamples : RemakeWeather::fireSamples).fetch_add(1,std::memory_order_relaxed);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
#endif

	void InstallEarly()
	{

	}

	void Install()
	{
#if defined(SKYRIM)
		stl::write_vfunc<0x38, WindParticleUpdate>(RE::VTABLE_NiParticleSystem[0]);
		stl::write_vfunc<0x0, NiSourceTexture_Destructor>(RE::VTABLE_NiSourceTexture[0]);
		stl::detour_thunk<BSImagespaceShader_DispatchComputeShader>(REL::RelocationID(100952, 107734));
		// Hook the end of the engine's world rendering (blended decals). The offset comes from the
		// address library (id 106583 on AE); verify the call opcode first so a mismatched offset can
		// never corrupt the engine.
		const auto blendedDecalsCall = REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308);
		const std::uint8_t blendedDecalsOpcode = *reinterpret_cast<const std::uint8_t*>(blendedDecalsCall);
		if (blendedDecalsOpcode == 0xE8) {
			stl::write_thunk_call<Main_RenderWorld_BlendedDecals>(blendedDecalsCall);
			logger::info("[Host] hooked the engine's blended-decals pass at {} (path tracing takes over after it)",
				reinterpret_cast<const void*>(blendedDecalsCall));
		} else {
			logger::warn("[Host] blended-decals hook skipped: opcode 0x{:02X} instead of a call at {}",
				blendedDecalsOpcode, reinterpret_cast<const void*>(blendedDecalsCall));
		}

		const auto createTriShapeA = REL::RelocationID(75473, 77259);
		const auto createTriShapeB = REL::RelocationID(75474, 77260);
		const auto createTriShapeC = REL::RelocationID(75475, 77261);
		const auto createTriShapeD = REL::RelocationID(75476, 77262);

		stl::write_thunk_call<MemoryManager_AllocateTriShape<>>(createTriShapeA.address() + 0x9f);
		stl::write_thunk_call<MemoryManager_AllocateTriShape<>>(createTriShapeB.address() + 0x87);
		stl::write_thunk_call<MemoryManager_AllocateTriShape<>>(createTriShapeC.address() + 0x82);
		stl::write_thunk_call<MemoryManager_AllocateTriShape<>>(createTriShapeD.address() + REL::Relocate(0x85, 0x87));

		stl::detour_thunk<BSGraphics_CreateTriShape>(createTriShapeA);
		stl::detour_thunk<BSGraphics_CreateTriShapeParticles>(createTriShapeB);
		stl::detour_thunk<BSGraphics_CreateTriShapeVertex>(createTriShapeC); // Landscape
		stl::detour_thunk<BSGraphics_CreateTriShapeIndex>(createTriShapeD);  // NiSkinPartition::Partition::buffData

		// This function is inlined in some places on AE
		//stl::detour_thunk<BSGraphics_CopyTriShapeVertices>(REL::RelocationID(74735, 76477));

		stl::detour_thunk<BSTriShape_ApplyBodyMorph>(REL::RelocationID(74720, 76460));
		stl::detour_thunk<BSTriShape_ApplyBodyMorphSkinned>(REL::RelocationID(74721, 76462));

		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSTriShape>>(RE::VTABLE_BSTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSDynamicTriShape>>(RE::VTABLE_BSDynamicTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSSubIndexTriShape>>(RE::VTABLE_BSSubIndexTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSInstanceTriShape>>(RE::VTABLE_BSInstanceTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSMultiStreamInstanceTriShape>>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSMultiIndexTriShape>>(RE::VTABLE_BSMultiIndexTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSSkinnedDecalTriShape>>(RE::VTABLE_BSSkinnedDecalTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSLODTriShape>>(RE::VTABLE_BSLODTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSSegmentedTriShape>>(RE::VTABLE_BSSegmentedTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSMeshLODTriShape>>(RE::VTABLE_BSMeshLODTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSLODMultiIndexTriShape>>(RE::VTABLE_BSLODMultiIndexTriShape[0]);
		stl::write_vfunc<0x0, BSTriShape_Dtor<RE::BSSubIndexLandTriShape>>(RE::VTABLE_BSSubIndexLandTriShape[0]);

		// Use a hook to update dynamic data, else we risk trying accessing dynamic data while the engine has already released it
		stl::detour_thunk<BSDynamicTriShape_UpdateDynamicData>(REL::RelocationID(69570, 70954));

		stl::detour_thunk<TriShape_Dtor>(REL::RelocationID(75480, 77267));

		stl::detour_thunk<BSTextureSet_SetTexture>(REL::RelocationID(20907, 0));

		// Terrain LOD
		stl::detour_thunk<BGSTerrainBlock_Load>(REL::RelocationID(30932, 31735));
		//stl::detour_thunk<BGSTerrainBlock_Dtor>(REL::RelocationID(30933, 31736));

		// Object LOD
		//stl::detour_thunk<BGSObjectBlock_Load>(REL::RelocationID(30737, 31575));

		// Two completely different functions for SE and AE, however the end hook address for both is NiMemFree
		//stl::write_thunk_call<BGSObjectBlock_Dtor>(REL::RelocationID(30730, 31634).address() + REL::Relocate(0x6D, 0x11A));

		// Tree LOD & Grass instanced geometry
		stl::detour_thunk<BSMultiStreamInstanceTriShape_AddGroup>(REL::RelocationID(74595, 76323));
		stl::detour_thunk<BSMultiStreamInstanceTriShape_RemoveGroup>(REL::RelocationID(74600, 76328));
		stl::detour_thunk<BSMultiStreamInstanceTriShape_AttachQueuedGroups>(REL::RelocationID(74603, 76335));

		// Landscape
		//stl::detour_thunk<TESObjectLAND_Attach3D>(REL::RelocationID(18334, 18750));
		//stl::detour_thunk<TESObjectLAND_Detach3D>(REL::RelocationID(18335, 18751));

		// Water
		//stl::detour_thunk<TESWaterSystem_AddWater>(REL::RelocationID(31388, 32179));
		//stl::detour_thunk<TESWaterSystem_RemoveWater>(REL::RelocationID(31391, 32182));

		/*stl::detour_thunk<NiCullingProcess_AppendVirtual>(REL::RelocationID(26533, 27130));
		stl::detour_thunk<BSCullingProcess_AppendVirtual>(REL::RelocationID(74807, 76556));*/

		stl::write_vfunc<0x18, NiCullingProcess_AppendVirtual<RE::NiCullingProcess>>(RE::VTABLE_NiCullingProcess[0]);
		stl::write_vfunc<0x18, NiCullingProcess_AppendVirtual<RE::BSFadeNodeCuller>>(RE::VTABLE_BSFadeNodeCuller[0]);
		stl::write_vfunc<0x18, NiCullingProcess_AppendVirtual<RE::BSCullingProcess>>(RE::VTABLE_BSCullingProcess[0]);

		stl::detour_thunk<BSBatchRenderer_RenderPassImmediately>(REL::RelocationID(100854, 107644));

		stl::detour_thunk<DrawWorld_BuildSceneLists>(REL::RelocationID(35630, 36643));

		McpNav::InstallHooks();

		auto* scene = Scene::GetSingleton();
		scene->g_FlowMapSize = reinterpret_cast<int32_t*>(REL::RelocationID(527644, 414596).address());
		scene->g_DisplacementCellTexCoordOffset = reinterpret_cast<float4*>(REL::RelocationID(528184, 415129).address());
		scene->g_DisplacementMeshFlowCellOffset = reinterpret_cast<RE::NiPoint2*>(REL::RelocationID(528164, 415109).address());
		scene->g_DisplacementMeshPos = reinterpret_cast<RE::NiPoint2*>(REL::RelocationID(516235, 402400).address());

		REL::Relocation<float*> g_Time{ REL::RelocationID(513213, 390953) };
		scene->g_Time = g_Time.get();

		scene->g_TreeLODAtlasTex = reinterpret_cast<RE::NiPointer<RE::NiSourceTexture>*>(REL::RelocationID(528222, 415172).address());

		REL::Relocation<bool*> g_BypassSubIndexVisibility{ REL::RelocationID(524687, 411302) };
		scene->g_BypassSubIndexVisibility = g_BypassSubIndexVisibility.get();

#elif defined(FALLOUT4)
		stl::detour_thunk<BSD3DResourceCreator_CreateBufferRequested>(REL::ID(2277441));
		stl::detour_thunk<BSD3DResourceCreator_PoolBucket_Dtor>(REL::ID(2277467));

		stl::detour_thunk<BGSTerrainBlock_Load>(REL::ID(2213536));
#endif

		logger::info("[Raytracing] Installed hooks");
	}

	void InstallD3D11(ID3D11Device* a_device)
	{
		stl::detour_vfunc<3, ID3D11Device_CreateBuffer>(a_device);
		stl::detour_vfunc<5, ID3D11Device_CreateTexture2D>(a_device);
	}
}
