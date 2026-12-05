#include "Emulator/Graphics/FragmentTransportResolve.h"

#include "Emulator/Graphics/FragmentTransportLayout.h"

#include "Kyty/Core/DbgAssert.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics::FragmentTransport {
namespace {

#include "host_shaders/fragment_wave_resolve_asm.inc"

// The kernels declare their parameters at byte zero. The guest vertex stage
// pushes its user data from byte zero too, so the parameters move to the
// pixel-stage slot that follows it.
String8 PlaceKernelParameters(String8 source, uint32_t offset)
{
	for (uint32_t member = 0; member < KERNEL_PARAMETER_BYTES / 4u; ++member)
	{
		const auto declared = String8::FromPrintf("OpMemberDecorate %%TransportParameters %u Offset %u\n", member, member * 4u);
		EXIT_IF(!source.ContainsStr(declared));
		source = source.ReplaceStr(declared, String8::FromPrintf("OpMemberDecorate %%TransportParameters %u Offset %u\n", member,
		                                                         offset + member * 4u));
	}
	return source;
}

String8 WriteTarget(uint32_t target, ResolveColorFormat format)
{
	String8 code;
	for (uint32_t component = 0; component < 4u; ++component)
	{
		code += String8::FromPrintf(
		    "%%resolve_index%u_%u = OpIAdd %%uint %%resolve_base %%resolve_offset%u_%u\n"
		    "%%resolve_pointer%u_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%result_buffer %%int_0 %%resolve_index%u_%u\n"
		    "%%resolve_word%u_%u = OpLoad %%uint %%resolve_pointer%u_%u\n",
		    target, component, target, component, target, component, target, component, target, component, target, component);
		if (format == ResolveColorFormat::Float)
		{
			code += String8::FromPrintf("%%resolve_float%u_%u = OpBitcast %%float %%resolve_word%u_%u\n", target, component, target, component);
		} else if (format == ResolveColorFormat::Sint)
		{
			code += String8::FromPrintf("%%resolve_sint%u_%u = OpBitcast %%int %%resolve_word%u_%u\n", target, component, target, component);
		}
	}
	if (format == ResolveColorFormat::Uint)
	{
		code += String8::FromPrintf("%%resolve_color%u = OpCompositeConstruct %%v4uint %%resolve_word%u_0 %%resolve_word%u_1 "
		                            "%%resolve_word%u_2 %%resolve_word%u_3\nOpStore %%resolve_output%u %%resolve_color%u\n",
		                            target, target, target, target, target, target, target);
	} else if (format == ResolveColorFormat::Sint)
	{
		code += String8::FromPrintf("%%resolve_color%u = OpCompositeConstruct %%resolve_v4int %%resolve_sint%u_0 %%resolve_sint%u_1 "
		                            "%%resolve_sint%u_2 %%resolve_sint%u_3\nOpStore %%resolve_output%u %%resolve_color%u\n",
		                            target, target, target, target, target, target, target);
	} else
	{
		code += String8::FromPrintf("%%resolve_color%u = OpCompositeConstruct %%v4float %%resolve_float%u_0 %%resolve_float%u_1 "
		                            "%%resolve_float%u_2 %%resolve_float%u_3\nOpStore %%resolve_output%u %%resolve_color%u\n",
		                            target, target, target, target, target, target, target);
	}
	return code;
}

} // namespace

String8 GenerateResolveSource(uint32_t descriptor_set, uint32_t parameter_offset, uint32_t color_write_mask, bool depth_export,
                              const ResolveColorFormat* target_formats)
{
	String8 interface;
	String8 annotations;
	String8 declarations;
	String8 writer(kFragmentResolveWriterSignature);
	writer += "%resolve_writer_entry = OpLabel\n%resolve_base = OpLoad %uint %base\n";
	bool need_uint_ptr   = false;
	bool need_sint_types = false;
	for (uint32_t target = 0; target < 8u; ++target)
	{
		if ((color_write_mask & (15u << (target * 4u))) == 0u)
		{
			continue;
		}
		const auto format = target_formats != nullptr ? target_formats[target] : ResolveColorFormat::Float;
		need_uint_ptr     = need_uint_ptr || format == ResolveColorFormat::Uint;
		need_sint_types   = need_sint_types || format == ResolveColorFormat::Sint;
	}
	if (need_uint_ptr)
	{
		declarations += "%resolve_ptr_output_v4uint = OpTypePointer Output %v4uint\n";
	}
	if (need_sint_types)
	{
		declarations += "%resolve_v4int = OpTypeVector %int 4\n"
		                "%resolve_ptr_output_v4int = OpTypePointer Output %resolve_v4int\n";
	}
	for (uint32_t target = 0; target < 8u; ++target)
	{
		if ((color_write_mask & (15u << (target * 4u))) == 0u)
		{
			continue;
		}
		const auto format   = target_formats != nullptr ? target_formats[target] : ResolveColorFormat::Float;
		const char* ptr_type = format == ResolveColorFormat::Uint
		                           ? "%resolve_ptr_output_v4uint"
		                           : (format == ResolveColorFormat::Sint ? "%resolve_ptr_output_v4int" : "%_ptr_Output_v4float");
		interface += String8::FromPrintf(" %%resolve_output%u", target);
		annotations += String8::FromPrintf("OpDecorate %%resolve_output%u Location %u\n", target, target);
		declarations += String8::FromPrintf("%%resolve_output%u = OpVariable %s Output\n", target, ptr_type);
		for (uint32_t component = 0; component < 4u; ++component)
		{
			declarations +=
			    String8::FromPrintf("%%resolve_offset%u_%u = OpConstant %%uint %u\n", target, component, 2u + target * 4u + component);
		}
		writer += WriteTarget(target, format);
	}
	if (depth_export)
	{
		interface += " %resolve_depth";
		annotations += "OpDecorate %resolve_depth BuiltIn FragDepth\n";
		declarations += String8::FromPrintf("%%resolve_ptr_output_float = OpTypePointer Output %%float\n"
		                                    "%%resolve_depth = OpVariable %%resolve_ptr_output_float Output\n"
		                                    "%%resolve_depth_offset = OpConstant %%uint %u\n",
		                                    OUTPUT_LANE_WORDS - 1u);
		writer += "%resolve_depth_index = OpIAdd %uint %resolve_base %resolve_depth_offset\n"
		          "%resolve_depth_pointer = OpAccessChain %_ptr_StorageBuffer_uint %result_buffer %int_0 %resolve_depth_index\n"
		          "%resolve_depth_word = OpLoad %uint %resolve_depth_pointer\n"
		          "%resolve_depth_float = OpBitcast %float %resolve_depth_word\n"
		          "OpStore %resolve_depth %resolve_depth_float\n";
	}
	writer += "OpReturn\nOpFunctionEnd\n";
	String8 source(kFragmentResolveCore);
	source = source.ReplaceStr("<resolve_interface>", interface);
	source = source.ReplaceStr("<resolve_annotations>", annotations);
	source = source.ReplaceStr("<resolve_declarations>", declarations);
	source = source.ReplaceStr("<resolve_writer>", writer);
	if (depth_export)
	{
		source = source.ReplaceStr("OpExecutionMode %main OriginUpperLeft", "OpExecutionMode %main OriginUpperLeft\nOpExecutionMode %main DepthReplacing");
	}
	source = source.ReplaceStr("<resolve_mask>", String8::FromPrintf("%u", color_write_mask));
	for (const char* buffer: {"record_buffer", "control_buffer", "reference_buffer", "result_buffer"})
	{
		source = source.ReplaceStr(String8::FromPrintf("OpDecorate %%%s DescriptorSet 0", buffer),
		                           String8::FromPrintf("OpDecorate %%%s DescriptorSet %u", buffer, descriptor_set));
	}
	return PlaceKernelParameters(source, parameter_offset);
}

} // namespace Kyty::Libs::Graphics::FragmentTransport

#endif
