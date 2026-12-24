#pragma once

#include <cstdint>
#include <cstring>

// finds the registers of the named constants of a d3d9 shader.
// the d3dx compiler stores the names in a comment in the bytecode (CTAB, see D3DXSHADER_CONSTANTTABLE)
namespace shader_constants
{
	constexpr int NotFound = -1;

	// returns the first float4 register of the constant, or NotFound if the shader doesn't use it
	inline int find_register(const void *code, size_t code_size, const char *name)
	{
		constexpr uint32_t CommentOpcode = 0xFFFE;
		constexpr uint32_t EndToken = 0x0000FFFF;
		constexpr uint32_t ConstantTableId = 0x42415443; // "CTAB"
		constexpr size_t ConstantInfoSize = 20;
		constexpr uint16_t RegisterSetFloat4 = 2;

		const uint8_t *const bytes = static_cast<const uint8_t *>(code);
		const auto read_u32 = [](const uint8_t *data) { uint32_t value; memcpy(&value, data, sizeof(value)); return value; };
		const auto read_u16 = [](const uint8_t *data) { uint16_t value; memcpy(&value, data, sizeof(value)); return value; };

		// the comments come right after the version token
		size_t pos = sizeof(uint32_t);
		while (pos + sizeof(uint32_t) <= code_size)
		{
			const uint32_t token = read_u32(bytes + pos);
			pos += sizeof(uint32_t);
			if (token == EndToken || (token & 0xFFFF) != CommentOpcode)
				break;

			const size_t comment_size = size_t(token >> 16) * sizeof(uint32_t);
			if (comment_size > code_size - pos)
				break;

			if (comment_size >= 5 * sizeof(uint32_t) && read_u32(bytes + pos) == ConstantTableId)
			{
				// all offsets are from the end of the id
				const uint8_t *const table = bytes + pos + sizeof(uint32_t);
				const size_t table_size = comment_size - sizeof(uint32_t);
				const size_t constant_count = read_u32(table + 12);
				const size_t constants_offset = read_u32(table + 16);

				for (size_t i = 0; i < constant_count; i++)
				{
					const size_t info_offset = constants_offset + i * ConstantInfoSize;
					if (info_offset + ConstantInfoSize > table_size)
						break;

					const uint8_t *const info = table + info_offset;
					const size_t name_offset = read_u32(info);
					const size_t name_size = strlen(name) + 1;
					if (name_offset > table_size || name_size > table_size - name_offset)
						continue;

					if (read_u16(info + 4) == RegisterSetFloat4 && memcmp(table + name_offset, name, name_size) == 0)
						return read_u16(info + 6);
				}
				break;
			}

			pos += comment_size;
		}

		return NotFound;
	}
}
