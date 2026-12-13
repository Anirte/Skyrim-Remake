#pragma once

#include "Interop/Material/MaterialBaseData.hlsli"
#include "Constants.h"

#include <mutex>
#include <type_traits>

class MaterialManager;
struct MaterialTexture; // [remake] declared in Core/MaterialTexture.h

struct MaterialBase
{
	using Data = MaterialBaseData;

	enum Type : uint16_t
	{
		Lighting = 0,
		Effect = 1,
		Grass = 2,
		Water = 3,
		BloodSplatter = 4,
		DistantTree = 5,
		Particle = 6,
		TruePBR = 7
	};

	// [remake] Type-erased owning pointer for the material payload. The concrete payload structs
	// derive from Data (MaterialBaseData, an interop struct shared with HLSL, so it cannot carry a
	// virtual destructor) and are created as make_unique<Derived>. Deleting them through a Data*
	// would be undefined behaviour; this wrapper records the real deleter at assignment time and
	// stays move-only, so existing `m_Data = eastl::make_unique<Derived>()` sites keep working.
	class DataPtr
	{
	public:
		DataPtr() = default;
		~DataPtr() { Reset(); }

		DataPtr(const DataPtr&) = delete;
		DataPtr& operator=(const DataPtr&) = delete;

		DataPtr(DataPtr&& a_other) noexcept { Adopt(a_other); }

		DataPtr& operator=(DataPtr&& a_other) noexcept
		{
			if (this != &a_other) {
				Reset();
				Adopt(a_other);
			}
			return *this;
		}

		template <class T>
		DataPtr& operator=(eastl::unique_ptr<T>&& a_ptr)
		{
			static_assert(std::is_base_of_v<Data, T>, "material payload must derive from MaterialBase::Data");
			Reset();
			m_Data = a_ptr.release();
			m_Destroy = [](Data* a_data) { delete static_cast<T*>(a_data); };
			return *this;
		}

		[[nodiscard]] Data* get() const noexcept { return m_Data; }
		explicit operator bool() const noexcept { return m_Data != nullptr; }

		void Reset() noexcept
		{
			if (m_Data && m_Destroy)
				m_Destroy(m_Data);
			m_Data = nullptr;
			m_Destroy = nullptr;
		}

	private:
		void Adopt(DataPtr& a_other) noexcept
		{
			m_Data = a_other.m_Data;
			m_Destroy = a_other.m_Destroy;
			a_other.m_Data = nullptr;
			a_other.m_Destroy = nullptr;
		}

		Data* m_Data = nullptr;
		void (*m_Destroy)(Data*) = nullptr;
	};

	MaterialBase() = default;

	MaterialBase(RE::BSShaderMaterial* shaderMaterial, uint64_t offset);

	// [remake] Virtual: materials are owned and deleted through MaterialBase*.
	virtual ~MaterialBase();

	void SetManager(const eastl::shared_ptr<MaterialManager>& managerPtr);

	virtual void UpdateData(RE::BSShaderMaterial* shaderMaterial);

	virtual void UpdateTextures(RE::BSShaderMaterial* shaderMaterial);

	virtual Data* GetData() { return m_Data.get(); }

	// [remake] Diffuse/alpha texture that drives alpha testing on the GPU OMM baker.
	// Returns nullptr for materials whose alpha does not come from a plain texture sample.
	virtual const MaterialTexture* GetPrimaryAlphaTexture() const { return nullptr; }

	virtual size_t GetDataSize() { return sizeof(Data); }

	uint64_t GetOffset() const { return m_Offset; }

	size_t GetAllocatedSize() const { return m_AllocatedSize; }

	void SetAllocation(uint64_t offset, size_t size)
	{
		m_Offset = offset;
		m_AllocatedSize = size;
	}

	// Material has to be aligned to 4 bytes by design, so we compress the offset to send as a uint32_t
	uint32_t GetOffsetComp() const { return static_cast<uint32_t>(m_Offset / 4); }

	uint32_t GetHashKey() const { return m_HashKey; }

	void Update(RE::BSShaderMaterial* shaderMaterial);

#if defined(FALLOUT4)
	virtual void UpdatePBR([[maybe_unused]] RE::BSShaderProperty* shaderProperty) {};
#endif

	protected:
	void Initialize(RE::BSShaderMaterial* shaderMaterial, uint64_t offset)
	{
		m_Offset = offset;
		m_HashKey = shaderMaterial->hashKey;
	}
	eastl::weak_ptr<MaterialManager> m_Manager;

	// Material buffer offset
	uint64_t m_Offset = 0;

	// Size of the block allocated in the material buffer, 0 if there is none
	size_t m_AllocatedSize = 0;

	// Material data sent to the GPU
	DataPtr m_Data;  // [remake] see DataPtr above

	uint32_t m_HashKey = std::numeric_limits<uint32_t>::max();

	uint64_t m_LastUpdate = Constants::INVALID_FRAME_INDEX;

	// Serializes Update() across workers when meshes share this material within a frame.
	std::mutex m_UpdateMutex;
};
