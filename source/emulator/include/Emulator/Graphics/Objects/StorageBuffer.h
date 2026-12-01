#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_OBJECTS_STORAGEBUFFER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_OBJECTS_STORAGEBUFFER_H_

#include "Kyty/Core/Common.h"

#include "Emulator/Common.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

struct StorageVulkanBuffer;

class StorageBufferGpuObject: public GpuObject
{
public:
	StorageBufferGpuObject(uint64_t stride, uint64_t num_records, bool ronly, bool allow_sub_offset = false,
	                       bool allow_unaligned_in_place = false)
	{
		params[0]  = stride;
		params[1]  = num_records;
		params[2]  = (allow_sub_offset ? 1ull : 0ull) | (allow_unaligned_in_place ? 2ull : 0ull);
		check_hash = true;
		read_only  = ronly;
		type       = Graphics::GpuMemoryObjectType::StorageBuffer;
	}

	bool Equal(const uint64_t* other) const override;

	[[nodiscard]] create_func_t              GetCreateFunc() const override;
	[[nodiscard]] create_from_objects_func_t GetCreateFromObjectsFunc() const override { return nullptr; };
	[[nodiscard]] write_back_func_t          GetWriteBackFunc() const override;
	[[nodiscard]] delete_func_t              GetDeleteFunc() const override;
	[[nodiscard]] update_func_t              GetUpdateFunc() const override;
};

// Write-back of a storage object whose only pending GPU write was published to
// guest memory on the device as `words` repeated over its whole range. Guest
// memory already holds the result, so the GPU copy is not read. False: the
// caller must use the byte write-back.
[[nodiscard]] bool StorageBufferWriteBackPublishedUniform(void* obj, uint64_t vaddr, uint64_t size,
                                                          const GpuWritebackPageCache::UniformWords& words, GpuWritebackResult* result);
// Write-back of a storage object whose last GPU write a device copy already
// published to guest memory: the GPU copy is read only to update the write-back
// snapshot; guest memory is not written. False: the caller must use the byte
// write-back.
[[nodiscard]] bool StorageBufferWriteBackPublishedDevice(GraphicContext* ctx, void* obj, uint64_t vaddr, uint64_t size,
                                                         GpuWritebackResult* result);
// Write-back from `data`, a device copy of the object taken earlier, instead of the
// object's memory, which later submissions may still write. False when the object
// observes depth metadata or does not cover exactly that range.
[[nodiscard]] bool StorageBufferWriteBackSnapshot(void* obj, uint64_t vaddr, uint64_t size, const void* data, GpuWritebackResult* result);

// Uploads only `runs` of a storage object whose other bytes already match guest
// memory. False when the object observes depth metadata, whose HTILE tracking
// reads every uploaded byte: the caller must then upload the whole object.
[[nodiscard]] bool StorageBufferUploadRuns(GraphicContext* ctx, void* obj, uint64_t vaddr, uint64_t size,
                                           const std::vector<GpuByteRun>& runs);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_OBJECTS_STORAGEBUFFER_H_ */
