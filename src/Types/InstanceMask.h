#pragma once

enum InstanceMask : uint8_t
{
	None = 0,
	Default = 1 << 0,
	Water = 1 << 1,
	FrustumCulled = 1 << 2,
	WindowCopy = 1 << 3,
	Foliage = 1 << 5, // [remake][grasscover] MergedInstanceMesh / TreeAnimMesh (excluded from GrassCoverSpawn rays)
	All = 0xFF
};

DEFINE_ENUM_FLAG_OPERATORS(InstanceMask);