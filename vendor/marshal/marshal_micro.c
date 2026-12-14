#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#define MARSHAL_INTERNAL
#include "marshal.h"

typedef struct{
	FILE *file;
	FILE *header;
	uint allocation_size;
}MarshalMicroParams;

boolean marshal_micro_gen_header_print_func(uint8 *data, size_t progress, size_t size, void *user)
{
	uint i = 0;
	if(((MarshalMicroParams *)user)->allocation_size <= progress)
		return FALSE;
	if(size > ((MarshalMicroParams *)user)->allocation_size - progress)
		size = ((MarshalMicroParams *)user)->allocation_size - progress;
	if(progress == 0)
		fprintf(((MarshalMicroParams *)user)->file, "%u", (uint)data[i++]);
	for(; i < size; i++)
		fprintf(((MarshalMicroParams *)user)->file, ", %u", (uint)data[i]);
	return TRUE;
}

void marshal_micro_clean_name(char *name_buffer, char *name, boolean capitalize)
{
	uint i, j;
	for(i = j = 0; name[i] != '\0' && j < MARSHAL_LIMIT_NAME_SIZE_MAX - 1; i++)
	{
		if((name[i] >= 'A' && name[i] <= 'Z') || (name[i] >= '0' && name[i] <= '9') || name[i] == '_')
			name_buffer[j++] = name[i];
		if(name[i] >= 'a' && name[i] <= 'z')
		{
			if(capitalize)
				name_buffer[j++] = name[i] + 'A' - 'a';
			else
				name_buffer[j++] = name[i];
		}else if(name[i] <= ' ')
			name_buffer[j++] = '_';
	}
	name_buffer[j] = '\0';
}

boolean marshal_micro_gen_dynamic_size(MarshalHandleHeader *h, uint32 type_id, size_t *size_of)
{
	uint32 type, vector, unit;
	uint8 *data, *end;
	boolean has_pointer = FALSE;
	char *n, *c;
	*size_of = 0;
	data = marshal_handle_parse_struct_find(h, type_id);
	end = data + MARSHAL_PACK_STRUCT_SIZE_GET(data);
	for(data += MARSHAL_STRUCT_HEADER_SIZE(data); data < end; data += MARSHAL_STRUCT_MEMBER_SIZE(data))
	{
		marshal_member_unpack(data, &type, &vector, &n, &unit, NULL, NULL, &c);
		has_pointer |= MARSHAL_TYPE_IS_POINTER(type);
		*size_of += MARSHAL_STRUCT_MEMBER_SIZE_OF(data);
	}
	return has_pointer;
}


unsigned char *my_prefix_find_alloctaionX(unsigned char *data, size_t data_length, unsigned int allocation_id, unsigned int type_id, size_t *content_size)
{
	uint32 pointer, type;
	uint64 i, add, size;
	for(i = 0; i + 12 < data_length; i += add)
	{
		size = ((uint64)data[MARSHAL_PAO_SIZE_START + 0]) |
				(((uint64)data[MARSHAL_PAO_SIZE_START + 1]) << 8) |
				(((uint64)data[MARSHAL_PAO_SIZE_START + 2]) << 16) |
				(((uint64)data[MARSHAL_PAO_SIZE_START + 3]) << 24) |
				(((uint64)data[MARSHAL_PAO_SIZE_START + 4]) << 32);
		pointer = ((MarshalAllocationID)data[MARSHAL_PAO_ALLOCATION_ID_START + 0]) |
					(((MarshalAllocationID)data[MARSHAL_PAO_ALLOCATION_ID_START + 1]) << 8) |
					(((MarshalAllocationID)data[MARSHAL_PAO_ALLOCATION_ID_START + 2]) << 16) |
					(((MarshalAllocationID)data[MARSHAL_PAO_ALLOCATION_ID_START + 3]) << 24);
		if(pointer == allocation_id)
		{
			type = (uint)data[1] | ((uint)data[MARSHAL_PAO_TYPE_HIGH] << 8);
			if(type != type_id || MARSHAL_PAO_DIM_START + (((data)[0] >> 5) & 7) + size + i > data_length)
				return NULL;
			*content_size = size;
			return &data[MARSHAL_PAO_DIM_START + (((data)[0] >> 5) & 7)];
		}
		add = MARSHAL_PAO_DIM_START + (((data)[0] >> 5) & 7) + size;
		if(add > 0xFFFFFFFFFFFFFFFF - data_length)
			return NULL;
		data += add;
	}
	return NULL;
}


boolean marshal_micro_gen(MarshalHandleHeader *h, char *file_name, char *header_file_name, char *prefix, boolean pack, boolean unpack, boolean not_little_endian)
{
	MarshalStructMembersHandle member_handle;
	MarshalStructMember members;
	FILE *file;
	char prefix_buffer[128], name_buffer[MARSHAL_LIMIT_NAME_SIZE_MAX];
	char capital_prefix[128];
	char *enum_names[256];
	uint8 *data, *d, *next, *end;
	uint32 type, vector, unit, struct_type_id, has_pointer;
	uint indirection, member_count;
	size_t size_of, structs_offset, offset, alignment_minus_one, marshal_size_of;
	char *n, *name, *comment, *struct_name; 
	MarshalMicroParams params;
	boolean types_used[MARSHAL_TYPE_END_OF_INTEGERS + 2] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	uint i, j;
	if(h == NULL)
		return FALSE;
	if((data = marshal_handle_parse_struct_find(h, MARSHAL_TYPE_ROOT_STRUCT)) == NULL)
		return FALSE;
	params.file = stdout;
	params.header = NULL;
	if(file_name != NULL && (params.file = fopen(file_name, "w")) == NULL)
		return FALSE;
	if(header_file_name != NULL && (params.header = fopen(header_file_name, "w")) == NULL)
		return FALSE;

	for(i = 0; i <  128 - 1 && prefix[i] != '\0' && prefix[i] != '.'; i++)
	{
		prefix_buffer[i] = capital_prefix[i] = prefix[i];
		if(prefix[i] >= 'a' && prefix[i] <= 'z')
			capital_prefix[i] -= 'a' - 'A'; 
	}
	prefix_buffer[i] = capital_prefix[i] = '_';
	i++;
	prefix_buffer[i] = capital_prefix[i] = '\0';
	prefix = prefix_buffer;

	params.allocation_size = h->sections[0].size + h->sections[1].size + h->sections[2].size + h->sections[3].size; /* FIX ME? */

	fprintf(params.file, "#include <stdlib.h>\n");
	fprintf(params.file, "#include <string.h>\n");
	if(params.header != NULL)
		fprintf(params.file, "#include <%s>\n", header_file_name);
	fprintf(params.file, "#define FALSE 0\n");
	fprintf(params.file, "#define TRUE !FALSE\n");
	fprintf(params.file, "#define %sHEADER_SIZE %u\n", capital_prefix, (uint)(h->sections[0].size + h->sections[1].size + h->sections[2].size + h->sections[3].size));
	fprintf(params.file, "unsigned char %sheader[%u] = {", prefix, params.allocation_size);
	marshal_handle_write_function(h, marshal_micro_gen_header_print_func, &params);
	fprintf(params.file, "};\n\n");

	n = "/* This file was generated by Marshal written by Eskil Steenberg Hald. www.unravel.org */\n";
	fprintf(params.file, n);
	if(params.header != NULL)
	{
		file = params.header;
		fprintf(params.header, n);
	}else
		file = params.file;
	if(!not_little_endian)
	{
		n = "/* This file will not run correctly on platforms tyhat are not little endian */\n";
		fprintf(params.file, n);
	}

	/* types definition */

	for(structs_offset = 0; marshal_struct_iterator(h, &structs_offset, NULL, NULL, NULL, NULL, &member_count, &member_handle);)
	{
		for(i = 0; i < member_count; i++)
		{
			marshal_struct_members(member_handle, &members, 1, i);
			if(members.type < 8)
				types_used[members.type] = TRUE;
			else if(members.type >= MARSHAL_TYPE_BOUND_UINT8 && members.type <= MARSHAL_TYPE_BOUND_UINT64)
					types_used[members.type + MARSHAL_TYPE_UINT8 - MARSHAL_TYPE_BOUND_UINT8] = TRUE;
			else if(members.type == MARSHAL_TYPE_REAL16)
				types_used[MARSHAL_TYPE_UINT16] = TRUE;
			else if(members.type == MARSHAL_TYPE_REAL32)
				types_used[MARSHAL_TYPE_END_OF_INTEGERS] = types_used[MARSHAL_TYPE_UINT32] = TRUE;
			else if(members.type == MARSHAL_TYPE_REAL64)
				types_used[MARSHAL_TYPE_END_OF_INTEGERS + 1] = types_used[MARSHAL_TYPE_UINT64]= TRUE;
		}
	}
	fprintf(file, "#if __STDC_VERSION__ >= 199901L\n");
	fprintf(file, "#include <stdint.h>\n");
	if(types_used[MARSHAL_TYPE_INT8])
		fprintf(file, "typedef int8_t int8;\n");
	if(types_used[MARSHAL_TYPE_INT16])
		fprintf(file, "typedef int16_t int16;\n");
	if(types_used[MARSHAL_TYPE_INT32])
		fprintf(file, "typedef int32_t int32;\n");
	if(types_used[MARSHAL_TYPE_INT64])
		fprintf(file, "typedef int64_t int64;\n");
	if(types_used[MARSHAL_TYPE_UINT8])
		fprintf(file, "typedef uint8_t uint8;\n");
	if(types_used[MARSHAL_TYPE_UINT16])
		fprintf(file, "typedef uint16_t uint16;\n");
	if(types_used[MARSHAL_TYPE_UINT32])
		fprintf(file, "typedef uint32_t uint32;\n");
	if(types_used[MARSHAL_TYPE_UINT64])
		fprintf(file, "typedef uint64_t uint64;\n");
	fprintf(file, "#elif defined(_MSC_BUILD)\n");
	if(types_used[MARSHAL_TYPE_INT8])
		fprintf(file, "typedef signed char int8;\n");
	if(types_used[MARSHAL_TYPE_INT16])
		fprintf(file, "typedef signed short int16;\n");
	if(types_used[MARSHAL_TYPE_INT32])
		fprintf(file, "typedef signed long int32;\n");
	if(types_used[MARSHAL_TYPE_INT64])
		fprintf(file, "typedef signed _int64 int64;\n");
	if(types_used[MARSHAL_TYPE_UINT8])
		fprintf(file, "typedef unsigned char uint8;\n");
	if(types_used[MARSHAL_TYPE_UINT16])
		fprintf(file, "typedef unsigned short uint16;\n");
	if(types_used[MARSHAL_TYPE_UINT32])
		fprintf(file, "typedef unsigned long uint32;\n");
	if(types_used[MARSHAL_TYPE_UINT64])
		fprintf(file, "typedef unsigned _int64 uint64;\n");
	fprintf(file, "#else\n");
	if(types_used[MARSHAL_TYPE_INT8])
		fprintf(file, "typedef signed char int8;\n");
	if(types_used[MARSHAL_TYPE_INT16])
		fprintf(file, "typedef signed short int16;\n");
	if(types_used[MARSHAL_TYPE_INT32])	
		fprintf(file, "typedef signed long int32;\n");
	if(types_used[MARSHAL_TYPE_INT64])
		fprintf(file, "typedef signed long long int64;\n");
	if(types_used[MARSHAL_TYPE_UINT8])
		fprintf(file, "typedef unsigned char uint8;\n");
	if(types_used[MARSHAL_TYPE_UINT16])
		fprintf(file, "typedef unsigned short uint16;\n");
	if(types_used[MARSHAL_TYPE_UINT32])
		fprintf(file, "typedef unsigned long uint32;\n");
	if(types_used[MARSHAL_TYPE_UINT64])
		fprintf(file, "typedef unsigned long long uint64;\n");
	fprintf(file, "#endif\n");

	/* union definition */

	if(not_little_endian)
	{
		fprintf(params.file, "typedef union{\n");
		if(types_used[MARSHAL_TYPE_INT8])
			fprintf(params.file, "\tint8 type_int8;\n");
		if(types_used[MARSHAL_TYPE_INT16])
			fprintf(params.file, "\tint16 type_int16;\n");
		if(types_used[MARSHAL_TYPE_INT32])
			fprintf(params.file, "\tint32 type_int32;\n");
		if(types_used[MARSHAL_TYPE_INT64])
			fprintf(params.file, "\tint64 type_int64;\n");
		if(types_used[MARSHAL_TYPE_UINT8])
			fprintf(params.file, "\tuint8 type_uint8;\n");
		if(types_used[MARSHAL_TYPE_UINT16])
			fprintf(params.file, "\tuint16 type_uint16;\n");
		if(types_used[MARSHAL_TYPE_UINT32])
			fprintf(params.file, "\tuint32 type_uint32;\n");
		if(types_used[MARSHAL_TYPE_UINT64])
			fprintf(params.file, "\tuint64 type_uint64;\n");
		if(types_used[MARSHAL_TYPE_END_OF_INTEGERS])
			fprintf(params.file, "\tfloat type_float;\n");
		if(types_used[MARSHAL_TYPE_END_OF_INTEGERS + 1])
			fprintf(params.file, "\tdouble type_double;\n");
		fprintf(params.file, "}PackUnion;\n\n");
	}

	/* enum definition */

	for(offset = 0; marshal_enum_iterator(h, &offset, &name, &member_count, enum_names, NULL);)
	{
		fprintf(file, "typedef enum{\n");

		marshal_micro_clean_name(name_buffer, enum_names[0], TRUE);
		fprintf(file, "\t%s", name_buffer);
		for(i = 1; i < member_count; i++)
		{
			marshal_micro_clean_name(name_buffer, enum_names[i], TRUE);
			fprintf(file, ",\n\t%s", name_buffer);
		}
		marshal_micro_clean_name(name_buffer, name, FALSE);
		fprintf(file, "\n}%s;\n\n", name_buffer);
	}

	/* struct forward declarations */
	structs_offset = 0;
	while((data = marshal_handle_memory_find(h, MARSHAL_BT_STRUCT, structs_offset, &size_of)) != NULL)
	{
		struct_name = data + MARSHAL_STRUCT_NAME_OFFSET;
		marshal_micro_clean_name(name_buffer, struct_name, FALSE);
		fprintf(file, "struct %s;\n", name_buffer);
		structs_offset += MARSHAL_PACK_STRUCT_SIZE_GET(data);
	}
	fprintf(file, "\n\n");

	/* struct definitions */

	structs_offset = 0;
	while((data = marshal_handle_memory_find(h, MARSHAL_BT_STRUCT, structs_offset, &size_of)) != NULL)
	{
		size_of = MARSHAL_PACK_STRUCT_SIZE_GET(data);
		struct_type_id = MARSHAL_PACK_STRUCT_TYPE_ID_GET(data);
		structs_offset += size_of;
		struct_name = data + MARSHAL_STRUCT_NAME_OFFSET;
		end = data + size_of;
		size_of = 0;
		d = data + MARSHAL_STRUCT_HEADER_SIZE(data);


		fprintf(file, "typedef struct{\n");
		offset = 0;
		for(d = data + MARSHAL_STRUCT_HEADER_SIZE(data); d < end; d += MARSHAL_STRUCT_MEMBER_SIZE(d))
		{
			marshal_member_unpack(d, &type, &vector, &name, &unit, NULL, NULL, &comment);
			if(type == MARSHAL_TYPE_POINTER_TEXT)
			{
				fprintf(file, "\tchar *");
			}else if(MARSHAL_TYPE_IS_STRUCT(type))
			{
				n = marshal_type_name(h, type);
				marshal_micro_clean_name(name_buffer, n, FALSE);
				fprintf(file, "\tstruct %s *", name_buffer);
			}else if(MARSHAL_TYPE_IS_POINTER(type))
			{
				fprintf(file, "\tvoid *");
			}else
			{
				n = marshal_type_name(h, type);
				marshal_micro_clean_name(name_buffer, n, FALSE);
				fprintf(file, "\t%s ", name_buffer);
			}
			marshal_micro_clean_name(name_buffer, name, FALSE);
			fprintf(file, "%s", name_buffer);
			if(vector != 1)
				fprintf(file, "[%u]", vector);
			if(comment != NULL && comment[0] != '\n')
				fprintf(file, "; /* %s */\n", comment);
			else
				fprintf(file, ";\n");
			if(MARSHAL_TYPE_IS_POINTER(type) && type != MARSHAL_TYPE_POINTER_TEXT)
				fprintf(file, "\tunsigned int %s_length;\n", name_buffer);
		}
		marshal_micro_clean_name(name_buffer, struct_name, FALSE);
		fprintf(file, "}%s;\n\n", name_buffer);

	}

	/* allocation header pack function  */
	if(pack)
	{
		fprintf(params.file, "void %spack_allocation_header(unsigned char *buffer, size_t content_size, unsigned int type, unsigned int allocation_id)\n", prefix);
		fprintf(params.file, "{\n");
		fprintf(params.file, "\tbuffer[%u] = (unsigned char)(%u);\n", MARSHAL_PAO_HEADER, MARSHAL_BT_ALLOCATION);
		fprintf(params.file, "\tbuffer[%u] = (unsigned char)(type & 0xFF);\n", MARSHAL_PAO_TYPE_LOW);
		fprintf(params.file, "\tbuffer[%u] = (unsigned char)((type >> 8) & 0xFF);\n", MARSHAL_PAO_TYPE_HIGH);
		fprintf(params.file, "\tbuffer[%u + 0] = (unsigned char)(content_size & 0xFF);\n", MARSHAL_PAO_SIZE_START);
		fprintf(params.file, "\tbuffer[%u + 1] = (unsigned char)((content_size >> 8) & 0xFF);\n", MARSHAL_PAO_SIZE_START);
		fprintf(params.file, "\tbuffer[%u + 2] = (unsigned char)((content_size >> 16) & 0xFF);\n", MARSHAL_PAO_SIZE_START);
		fprintf(params.file, "\tbuffer[%u + 3] = (unsigned char)((content_size >> 24) & 0xFF);\n", MARSHAL_PAO_SIZE_START);
		fprintf(params.file, "\tbuffer[%u + 4] = (unsigned char)(((unsigned long long)content_size >> 32) & 0xFF);\n", MARSHAL_PAO_SIZE_START);
		fprintf(params.file, "\tbuffer[%u + 0] = (unsigned char)(allocation_id & 0xFF);\n", MARSHAL_PAO_ALLOCATION_ID_START);
		fprintf(params.file, "\tbuffer[%u + 1] = (unsigned char)((allocation_id >> 8) & 0xFF);\n", MARSHAL_PAO_ALLOCATION_ID_START);
		fprintf(params.file, "\tbuffer[%u + 2] = (unsigned char)((allocation_id >> 16) & 0xFF);\n", MARSHAL_PAO_ALLOCATION_ID_START);
		fprintf(params.file, "\tbuffer[%u + 3] = (unsigned char)((allocation_id >> 24) & 0xFF);\n", MARSHAL_PAO_ALLOCATION_ID_START);
		fprintf(params.file, "}\n\n");
	}
	/* find allocation function  */
	if(unpack)
	{
		fprintf(params.file, "unsigned char *%sfind_alloctaion(unsigned char *data, size_t data_length, unsigned int allocation_id, unsigned int type_id, size_t *content_size)\n", prefix);
		fprintf(params.file, "{\n");
		fprintf(params.file, "\tuint32 pointer, type;\n");
		fprintf(params.file, "\tsize_t i, add, size;\n");
		fprintf(params.file, "\t*content_size = 0;\n");
		fprintf(params.file, "\tif(allocation_id == 0)\n");
		fprintf(params.file, "\t\treturn NULL;\n");
		fprintf(params.file, "\tfor(i = 0; i + 12 < data_length; i += add)\n");
		fprintf(params.file, "\t{\n");
		fprintf(params.file, "\t\tsize = ((size_t)data[%u]) |\n", (uint)MARSHAL_PAO_SIZE_START);
		fprintf(params.file, "\t\t\t(((size_t)data[%u]) << 8) |\n", (uint)MARSHAL_PAO_SIZE_START + 1);
		fprintf(params.file, "\t\t\t(((size_t)data[%u]) << 16) |\n", (uint)MARSHAL_PAO_SIZE_START + 2);
		fprintf(params.file, "\t\t\t(((size_t)data[%u]) << 24) |\n", (uint)MARSHAL_PAO_SIZE_START + 3);
		fprintf(params.file, "\t\t\t(size_t)(((unsigned long long)data[%u]) << 32);\n", (uint)MARSHAL_PAO_SIZE_START + 4);
		fprintf(params.file, "\t\tpointer = ((uint32)data[%u]) |\n", (uint)MARSHAL_PAO_ALLOCATION_ID_START);
		fprintf(params.file, "\t\t\t(((uint32)data[%u]) << 8) |\n", (uint)MARSHAL_PAO_ALLOCATION_ID_START + 1);
		fprintf(params.file, "\t\t\t(((uint32)data[%u]) << 16) |\n", (uint)MARSHAL_PAO_ALLOCATION_ID_START + 2);
		fprintf(params.file, "\t\t\t(((uint32)data[%u]) << 24);\n", (uint)MARSHAL_PAO_ALLOCATION_ID_START + 3);
		fprintf(params.file, "\t\tif(pointer == allocation_id)\n");
		fprintf(params.file, "\t\t{\n");
		fprintf(params.file, "\t\t\ttype = (uint32)data[%u] | ((uint32)data[%u] << 8);\n", (uint)MARSHAL_PAO_TYPE_LOW, (uint)MARSHAL_PAO_TYPE_HIGH);
		fprintf(params.file, "\t\t\tif(type != type_id || %u + (((data)[0] >> 5) & 7) + size + i > data_length)\n", (uint)MARSHAL_PAO_DIM_START);
		fprintf(params.file, "\t\t\t\treturn NULL;\n");
		fprintf(params.file, "\t\t\t*content_size = size;\n");
		fprintf(params.file, "\t\t\treturn &data[%u + (((data)[0] >> 5) & 7)];\n", (uint)MARSHAL_PAO_DIM_START);
		fprintf(params.file, "\t\t}\n");
		fprintf(params.file, "\t\tadd = %u + (((data)[0] >> 5) & 7) + size;\n", (uint)MARSHAL_PAO_DIM_START);
		fprintf(params.file, "\t\tif(add > 0xFFFFFFFFFFFFFFFF - data_length)\n");
		fprintf(params.file, "\t\t\treturn NULL;\n");
		fprintf(params.file, "\t\tdata += add;\n");
		fprintf(params.file, "\t}\n");
		fprintf(params.file, "\treturn NULL;\n");
		fprintf(params.file, "}\n\n");
	}

	/* function externs */

	structs_offset = 0;
	while((data = marshal_handle_memory_find(h, MARSHAL_BT_STRUCT, structs_offset, &size_of)) != NULL)
	{
		size_of = MARSHAL_PACK_STRUCT_SIZE_GET(data);
		struct_type_id = MARSHAL_PACK_STRUCT_TYPE_ID_GET(data);
		structs_offset += size_of;
		struct_name = data + MARSHAL_STRUCT_NAME_OFFSET;
		marshal_micro_clean_name(name_buffer, struct_name, FALSE);
		if(unpack)
		{
			fprintf(params.file, "extern unsigned char *%sunpack_%s(unsigned int id, unsigned char *data, size_t data_length, size_t *count, unsigned char *aligned_memory);\n", prefix, struct_name);
			fprintf(params.file, "extern void %sunpack_%s_size(unsigned int id, unsigned int expected_type, unsigned char *data, size_t data_length, size_t *used);\n", prefix, name_buffer, name_buffer);
		}
		if(pack)
		{
			fprintf(params.file, "extern size_t %spack_%s(%s *s, unsigned int count, unsigned char *buffer, unsigned int *id);\n", prefix, name_buffer, name_buffer);
			if(marshal_micro_gen_dynamic_size(h, struct_type_id, &size_of))
				fprintf(params.file, "extern size_t %spack_%s_size(%s *s, unsigned int count);\n", prefix, name_buffer, name_buffer);
		}
	}
	fprintf(params.file, "\n");

	/* function generation */

	structs_offset = 0;
	while((data = marshal_handle_memory_find(h, MARSHAL_BT_STRUCT, structs_offset, &size_of)) != NULL)
	{
		marshal_size_of = marshal_struct_unpack_sizeof(data);
		size_of = MARSHAL_PACK_STRUCT_SIZE_GET(data);
		struct_type_id = MARSHAL_PACK_STRUCT_TYPE_ID_GET(data);
		structs_offset += size_of;
		struct_name = data + MARSHAL_STRUCT_NAME_OFFSET;
		end = data + size_of;
		size_of = 0;
		d = data + MARSHAL_STRUCT_HEADER_SIZE(data);

		if(unpack)
		{
			fprintf(params.file, "unsigned char *%sunpack_%s(unsigned int id, unsigned char *data, size_t data_length, size_t *count, unsigned char *aligned_memory)\n{\n", prefix, struct_name);
			fprintf(params.file, "\t%s *s;\n", struct_name);
			fprintf(params.file, "\tunsigned int i, pointer;\n");
			fprintf(params.file, "\tunsigned char *b;\n");
			fprintf(params.file, "\tchar *string;\n");
			fprintf(params.file, "\tsize_t c, member_count, content_size;\n");
			fprintf(params.file, "\tb = %sfind_alloctaion(data, data_length, id, %u, count);\n\tc = *count = *count / %u;\n", prefix, struct_type_id, (uint)marshal_size_of);
			fprintf(params.file, "\tif(c == 0)\n\t\treturn aligned_memory;\n", prefix);
			fprintf(params.file, "\ts = (%s *)aligned_memory;\n", struct_name);
			fprintf(params.file, "\taligned_memory += ((sizeof(%s) * c) + 7) & ~7;\n", struct_name);
			fprintf(params.file, "\tfor(i = 0; i < c; i++)\n\t{\n", struct_name);	
			offset = 0;
			for(d = data + MARSHAL_STRUCT_HEADER_SIZE(data); d < end; d += MARSHAL_STRUCT_MEMBER_SIZE(d))
			{
				marshal_member_unpack(d, &type, &vector, &name, &unit, NULL, NULL, &comment);
				marshal_micro_clean_name(name_buffer, name, FALSE);
				size_of = MARSHAL_STRUCT_MEMBER_SIZE_OF(d);
				if(MARSHAL_TYPE_IS_STRUCT(type))
				{
					fprintf(params.file, "\t\tmemcpy(&s[i].%s, &aligned_memory, sizeof(void *));\n", name_buffer, (uint)offset);
					fprintf(params.file, "\t\tmemcpy(&pointer, &b[%u], 4);\n", (uint)offset);
					n = marshal_type_name(h, type);
					marshal_micro_clean_name(name_buffer, n, FALSE);
					fprintf(params.file, "\t\taligned_memory = %sunpack_%s(pointer, data, data_length, &member_count, aligned_memory);\n", prefix, name_buffer);
					fprintf(params.file, "\t\tif(member_count == 0)\n");
					marshal_micro_clean_name(name_buffer, name, FALSE);
					fprintf(params.file, "\t\t\ts[i].%s = NULL;\n", name_buffer);
					fprintf(params.file, "\t\ts[i].%s_length = member_count;\n", name_buffer);
				}else if(type == MARSHAL_TYPE_POINTER_TEXT)
				{
					fprintf(params.file, "\t\tmemcpy(&s[i].%s, &aligned_memory, sizeof(void *));\n", name_buffer, (uint)offset);
					fprintf(params.file, "\t\tmemcpy(&pointer, &b[%u], 4);\n", (uint)offset);
					fprintf(params.file, "\t\tstring = %sfind_alloctaion(data, data_length, pointer, %u, &content_size);\n", prefix, MARSHAL_TYPE_TEXT);
					fprintf(params.file, "\t\tif(string != NULL)\n\t\t{\n");
					fprintf(params.file, "\t\t\tmemcpy(aligned_memory, string, --content_size);\n");
					fprintf(params.file, "\t\t\taligned_memory[content_size] = 0;\n");
					fprintf(params.file, "\t\t\taligned_memory += (content_size + 8) & ~7;\n");
					fprintf(params.file, "\t\t}else\n");
					fprintf(params.file, "\t\t\ts[i].%s = NULL;\n", name_buffer);
				} else if(MARSHAL_TYPE_IS_ENUM(type))
				{
					fprintf(params.file, "\t\t&s[i].%s = (int)b;\n", name_buffer, offset);
				}else if(type == MARSHAL_TYPE_TEXT)
				{
					fprintf(params.file, "\t\tmemcpy(&s[i].%s, &b[%u], %u);\n", name_buffer, (uint)offset, (uint)(size_of - 1));
					fprintf(params.file, "\t\ts[i].%s[%u] = \'\\0\';\n", name_buffer, (uint)(size_of - 1));
				}else
					fprintf(params.file, "\t\tmemcpy(&s[i].%s, &b[%u], %u);\n", name_buffer, (uint)offset, (uint)size_of);
				offset += size_of;
			}
			fprintf(params.file, "\t\tb += %u;\n", offset);
			fprintf(params.file, "\t}\n\treturn aligned_memory;\n");
			fprintf(params.file, "}\n\n");


			marshal_micro_clean_name(name_buffer, struct_name, FALSE);
			fprintf(params.file, "void %sunpack_%s_size(unsigned int id, unsigned int expected_type, unsigned char *data, size_t data_length, size_t *used)\n{\n", prefix, name_buffer, name_buffer);
			fprintf(params.file, "\tunsigned int i;\n");
			fprintf(params.file, "\tunsigned char *b, *s;\n");
			fprintf(params.file, "\tuint32 pointer;\n");
			fprintf(params.file, "\tsize_t string_length, count;\n");
			fprintf(params.file, "\tb = %sfind_alloctaion(data, data_length, id, %u, &count);\n", prefix, struct_type_id);
			fprintf(params.file, "\tif(b == NULL)\n");
			fprintf(params.file, "\t\treturn;\n");
			if(marshal_micro_gen_dynamic_size(h, struct_type_id, &size_of))
			{
				fprintf(params.file, "\t*used += (((count / %u) * sizeof(%s)) + 7) & (~7);\n", (uint)size_of, struct_name);
				fprintf(params.file, "\tfor(i = 0; i < count; i++)\n");
				fprintf(params.file, "\t{\n");
				fprintf(params.file, "\t\tif(*used > 16 + (data_length << 2))\n");
				fprintf(params.file, "\t\t\treturn;\n");
				offset = 0;
				for(d = data + MARSHAL_STRUCT_HEADER_SIZE(data); d < end; d += MARSHAL_STRUCT_MEMBER_SIZE(d))
				{
					size_of = MARSHAL_STRUCT_MEMBER_SIZE_OF(d);
					marshal_member_unpack(d, &type, &vector, &name, &unit, NULL, NULL, &comment);
					marshal_micro_clean_name(name_buffer, name, FALSE);
					if(MARSHAL_TYPE_IS_STRUCT(type))
					{
						fprintf(params.file, "\t\tmemcpy(&pointer, &b[%u], sizeof(uint32));\n", (uint)offset);
						fprintf(params.file, "\t\tif(pointer != 0)\n");
						n = marshal_type_name(h, type);
						marshal_micro_clean_name(name_buffer, n, FALSE);
						fprintf(params.file, "\t\t\t%sunpack_%s_size(pointer, %u, data, data_length, used);\n", prefix, name_buffer, type);					
					}else if(MARSHAL_TYPE_POINTER_TEXT == type)
					{
						fprintf(params.file, "\t\tmemcpy(&pointer, &b[%u], sizeof(uint32));\n", (uint)offset);
						fprintf(params.file, "\t\tif(pointer != 0)\n");
						fprintf(params.file, "\t\t{\n");
						fprintf(params.file, "\t\t\tif(%sfind_alloctaion(data, data_length, id, 64, &string_length) != NULL)\n", prefix);
						fprintf(params.file, "\t\t\t\t*used += (string_length + 7) & (~7);\n");
						fprintf(params.file, "\t\t}\n");
					}

					offset += size_of;
				}
				fprintf(params.file, "\t\tb += %u;\n", offset);
				fprintf(params.file, "\t}\n");
			}else
			{
				fprintf(params.file, "\t*used += (((count / %u) * sizeof(%s)) + 7) & (~7);\n", (uint)size_of, struct_name);
			}
			fprintf(params.file, "}\n\n");
		}


		if(pack)
		{
			marshal_micro_clean_name(name_buffer, struct_name, FALSE);
			fprintf(params.file, "size_t %spack_%s(%s *s, unsigned int count, unsigned char *buffer, unsigned int *id)\n{\n", prefix, name_buffer, name_buffer);
			fprintf(params.file, "\tunsigned int i, j;\n");
			fprintf(params.file, "\tunsigned char *b;\n");
			fprintf(params.file, "\tsize_t used;\n");
			if(not_little_endian)
				fprintf(params.file, "\tPackUnion pack;\n");
			fprintf(params.file, "\tb = buffer;\n");
			size_of = 0;
			for(d = data + MARSHAL_STRUCT_HEADER_SIZE(data); d < end; d += MARSHAL_STRUCT_MEMBER_SIZE(d))
				size_of += MARSHAL_STRUCT_MEMBER_SIZE_OF(d);
			fprintf(params.file, "\tused = count * %u + %u;\n", (uint)size_of, MARSHAL_PAO_DIM_START);


			fprintf(params.file, "\t%spack_allocation_header(b, count * %u, %u, (*id)++);\n", prefix, (uint)size_of, struct_type_id);
			fprintf(params.file, "\tb += %u;\n", MARSHAL_PAO_DIM_START);
			fprintf(params.file, "\tfor(i = 0; i < count; i++)\n");
			fprintf(params.file, "\t{\n");
			offset = 0;
			for(d = data + MARSHAL_STRUCT_HEADER_SIZE(data); d < end; d += MARSHAL_STRUCT_MEMBER_SIZE(d))
			{
				marshal_member_unpack(d, &type, &vector, &name, &unit, NULL, NULL, &comment);
				marshal_micro_clean_name(name_buffer, name, FALSE);
				size_of = MARSHAL_STRUCT_MEMBER_SIZE_OF(d);
				if(MARSHAL_TYPE_IS_STRUCT(type))
				{
					fprintf(params.file, "\t\tif(s->%s_length != 0 && s->%s != NULL)\n", name_buffer, name_buffer);
					fprintf(params.file, "\t\t{\n");
					fprintf(params.file, "\t\t\tmemcpy(&b[%u], id, 4);\n", (uint)offset);
					n = marshal_type_name(h, type);
					marshal_micro_clean_name(name_buffer, n, FALSE);
					fprintf(params.file, "\t\t\tused += %spack_%s", prefix, name_buffer);
					marshal_micro_clean_name(name_buffer, name, FALSE);
					fprintf(params.file, "(s->%s, s->%s_length, &buffer[used], id);\n", name_buffer, name_buffer);
					fprintf(params.file, "\t\t}else\n");
					fprintf(params.file, "\t\t\tmemset(&b[%u], 0, 4);\n", (uint)offset);
				} else if(type == MARSHAL_TYPE_POINTER_TEXT)
				{
					fprintf(params.file, "\t\tif(s->%s != NULL)\n", name_buffer);
					fprintf(params.file, "\t\t{\n");
					fprintf(params.file, "\t\t\tsize_t string_length;\n");
					fprintf(params.file, "\t\t\tfor(string_length = 0; s->%s[string_length] != 0; string_length++);\n", name_buffer);
					fprintf(params.file, "\t\t\tmemcpy(&b[%u], id, 4);\n", (uint)offset);
					fprintf(params.file, "\t\t\t%spack_allocation_header(&buffer[used], ++string_length, %u, (*id)++);\n", prefix, MARSHAL_TYPE_TEXT);
					fprintf(params.file, "\t\t\tmemcpy(&buffer[used + %u], s->%s, string_length);\n", MARSHAL_PAO_DIM_START, name_buffer);
					fprintf(params.file, "\t\t\tused += string_length + %u;\n", MARSHAL_PAO_DIM_START);
					fprintf(params.file, "\t\t}else\n");
					fprintf(params.file, "\t\t\tmemset(&b[%u], 0, 4);\n", (uint)offset);
				}else if(MARSHAL_TYPE_IS_ENUM(type))
				{
					fprintf(params.file, "\t\tb[%u] = (unsigned char)&s->%s;\n", (uint)offset, name_buffer);
				}else if(type == MARSHAL_TYPE_TEXT)
				{
					fprintf(params.file, "\t\tmemcpy(&b[%u], &s->%s, %u);\n", (uint)offset, name_buffer, (uint)(size_of - 1));
					fprintf(params.file, "\t\t&b[%u] = \'\\0\';\n", (uint)(size_of - 1));
				}else if(!not_little_endian || type >= MARSHAL_TYPE_END_OF_NUMBERS)
				{
					fprintf(params.file, "\t\tmemcpy(&b[%u], &s->%s, %u);\n", (uint)offset, name_buffer, (uint)size_of);
				}else
				{
					n = marshal_type_name(h, type);
					if(vector == 1)
					{
						fprintf(params.file, "\t\tpack.type_%s = s->%s;\n", n, name_buffer);
						for(i = 0; i < marshal_type_size[type]; i++)
							fprintf(params.file, "\t\tb[%u] = (pack.type_uint%u >> %u) & 0xFF;\n", (uint)offset + i, marshal_type_size[type] * 8, i * 8);
					}else
					{
						fprintf(params.file, "\t\tfor(j = 0; j < %u; j++)\n\t\t{\n", vector);
						fprintf(params.file, "\t\t\tpack.type_%s = s->%s[j];\n", n, name_buffer);
						for(i = 0; i < marshal_type_size[type]; i++)
							fprintf(params.file, "\t\t\tb[j * %u + %u] = (pack.type_uint%u >> %u) & 0xFF;\n", (uint)marshal_type_size[type], (uint)offset + i, (uint)marshal_type_size[type] * 8, i * 8);
						fprintf(params.file, "\t\t}\n", vector);
					}
				}
				
				offset += size_of;
			}
			fprintf(params.file, "\t\tb += %u;\n", (uint)offset);
			fprintf(params.file, "\t\ts++;\n", (uint)offset);
			fprintf(params.file, "\t}\n");
			fprintf(params.file, "\treturn used;\n");
			fprintf(params.file, "}\n\n");

			if(marshal_micro_gen_dynamic_size(h, struct_type_id, &size_of))
			{
				marshal_micro_clean_name(name_buffer, struct_name, FALSE);
				fprintf(params.file, "size_t %spack_%s_size(%s *s, unsigned int count)\n{\n", prefix, name_buffer, name_buffer);
				fprintf(params.file, "\tunsigned int i, j;\n");
				fprintf(params.file, "\tsize_t used;\n");
				fprintf(params.file, "\tused = count * %u + %u;\n", (uint)size_of, MARSHAL_PAO_DIM_START);
				fprintf(params.file, "\tfor(i = 0; i < count; i++)\n");
				fprintf(params.file, "\t{\n");
				offset = 0;
				for(d = data + MARSHAL_STRUCT_HEADER_SIZE(data); d < end; d += MARSHAL_STRUCT_MEMBER_SIZE(d))
				{
					marshal_member_unpack(d, &type, &vector, &name, &unit, NULL, NULL, &comment);
					marshal_micro_clean_name(name_buffer, name, FALSE);
					if(MARSHAL_TYPE_IS_STRUCT(type))
					{
						fprintf(params.file, "\t\tif(s[i].%s_length != 0 && s[i].%s != NULL)\n", name_buffer, name_buffer);
						if(marshal_micro_gen_dynamic_size(h, type, &size_of))
						{
							n = marshal_type_name(h, type);
							marshal_micro_clean_name(name_buffer, n, FALSE);
							fprintf(params.file, "\t\t\tused += %spack_%s_size", prefix, name_buffer);
							marshal_micro_clean_name(name_buffer, name, FALSE);
							fprintf(params.file, "(s[i].%s, s[i].%s_length);\n", name_buffer, name_buffer);
						}else
						{
							marshal_micro_clean_name(name_buffer, name, FALSE);
							fprintf(params.file, "\t\t\tused += %u * s[i].%s_length + %u;\n", (uint)size_of, name_buffer, MARSHAL_PAO_DIM_START);
						}
					}
					if(type == MARSHAL_TYPE_POINTER_TEXT)
					{
						fprintf(params.file, "\t\tif(s[i].%s != NULL)\n", name_buffer);
						fprintf(params.file, "\t\t{\n", name_buffer);
						fprintf(params.file, "\t\t\tfor(j = 0; s[i].%s[j] != 0; j++);\n", name_buffer);
						fprintf(params.file, "\t\t\tused += j + 1 + %u;\n", (uint)MARSHAL_PAO_DIM_START);
						fprintf(params.file, "\t\t}\n", name_buffer);

					}
				}					
				fprintf(params.file, "\t}\n");
				fprintf(params.file, "\treturn used;\n");
				fprintf(params.file, "}\n\n");
			}
		}
	}

	data = marshal_handle_memory_find(h, MARSHAL_BT_STRUCT, 0, &size_of);
	struct_name = data + MARSHAL_STRUCT_NAME_OFFSET;

	/* root functions */

	if(unpack)
	{
		if(params.header != NULL)
		{
			fprintf(params.header, "/* %sunpack_size must be called before unpacking to determain that the marshal structure is valid,\n doesnt contain infinite loops and how much memory will be required to unpack it. */\n", prefix);
			fprintf(params.header, "extern size_t %sunpack_size(unsigned char *data, size_t data_length);\n\n", prefix, struct_name);
			fprintf(params.header, "/* %sunpack will unpack the data and use the memory provided by aligned_memory, that must be at least\n the size retruned by %sunpack_size, and muse be aligned to an even 8 bytes (all memory returned by\nmalloc and / calloc are guaranteed to have the right alignment requirement) */\n", prefix, prefix);
			fprintf(params.header, "extern %s *%sunpack(unsigned char *data, size_t data_length, unsigned char *aligned_memory);\n\n", struct_name, prefix);
		}
		fprintf(params.file, "%s *%sunpack(unsigned char *data, size_t data_length, unsigned char *aligned_memory)\n{\n", struct_name, prefix);
		fprintf(params.file, "\tsize_t count;\n");
		fprintf(params.file, "\t%sunpack_%s(1, &data[%sHEADER_SIZE], data_length - %sHEADER_SIZE, &count, aligned_memory);\n", prefix, struct_name, capital_prefix, capital_prefix);
		fprintf(params.file, "\treturn (%s *)aligned_memory;\n", struct_name);
		fprintf(params.file, "}\n");

		fprintf(params.file, "size_t %sunpack_size(unsigned char *data, size_t data_length)\n{\n", prefix, struct_name);
		fprintf(params.file, "\tunsigned int i;\n");
		fprintf(params.file, "\tsize_t output = 0;\n");
		fprintf(params.file, "\tif(data_length <= %sHEADER_SIZE)\n\t\treturn 0;\n", capital_prefix);
		fprintf(params.file, "\tfor(i = 0; i < %sHEADER_SIZE; i++)\n\t\tif(data[i] != %sheader[i])\n\t\t\treturn 0;\n", capital_prefix, prefix);
		fprintf(params.file, "\t%sunpack_%s_size(1, 64,  &data[%sHEADER_SIZE], data_length - %sHEADER_SIZE, &output);\n", prefix, struct_name, capital_prefix, capital_prefix);
		fprintf(params.file, "\tif(output > 16 + (data_length << 2))\n");
		fprintf(params.file, "\t\treturn 0;\n");
		fprintf(params.file, "\treturn output;\n");
		fprintf(params.file, "}\n");
	}
	if(pack)
	{
		if(params.header != NULL)
		{
			fprintf(params.header, "/* %spack_size computes how much memory is needed to store the data structure in its serialized form */\n", prefix);
			fprintf(params.header, "extern size_t %spack_size(%s *p);\n\n", prefix, struct_name);
			fprintf(params.header, "/* %spack packs the data in to buffer. buffer must be at least the size returned by %spack_size,\n but has no alignment requirements. */\n", prefix, prefix);
			fprintf(params.header, "extern void %spack(%s *p, unsigned char *buffer);\n", prefix, struct_name);
		}
		fprintf(params.file, "void %spack(%s *p, unsigned char *buffer)\n{\n", prefix, struct_name);
		fprintf(params.file, "\tunsigned int id = 1;\n");
		fprintf(params.file, "\tmemcpy(buffer, %sheader, %sHEADER_SIZE);\n", prefix, capital_prefix);
		fprintf(params.file, "\t%spack_%s(p, 1, &buffer[%sHEADER_SIZE], &id);\n", prefix, struct_name, capital_prefix);
		fprintf(params.file, "}\n\n");

		fprintf(params.file, "size_t %spack_size(%s *p)\n{\n", prefix, struct_name);
		if(marshal_micro_gen_dynamic_size(h, MARSHAL_TYPE_ROOT_STRUCT, &size_of))
		{
			fprintf(params.file, "\treturn %spack_%s_size(p, 1)", prefix, struct_name);
			fprintf(params.file, " + %sHEADER_SIZE;\n", capital_prefix);
		}else
			fprintf(params.file, "\treturn %u + %sHEADER_SIZE;\n", (uint)size_of, capital_prefix);
		fprintf(params.file, "}\n");
	}

	if(params.file != stdout)
		fclose(params.file);
	if(params.header != NULL)
		fclose(params.header);
	return TRUE;
}


void marshal_micro_gen_test(void)
{
	MarshalHandleHeader *h;
	uint i, semicolon, type_count = 0;
	char  *s, *string = 
	"#define SOMETHING 25\n"
	"enum{\n"
	"ONE = 47,\n"
	"TWO = 7274,\n"
	"THREE = 0xFF\n"
	"}MyEnum;\n"
	"typedef struct{\n"
	"	int8 hello; /* My comment! */\n"
	"	uint16 world[4] = {36, 39, 0, 73} $kilo;\n"
	"	char text[32];\n"
	"}MyStruct;\n";
	h = marshal_parser_from_c_code(string, 1024, FALSE);

//	marshal_print(h, NULL, FALSE);
//	for(s = string; *s != 0; s = marshal_parser_member(s, &member, FALSE, h, types, type_count));

	marshal_micro_gen(h, NULL, NULL, "my_prefix", FALSE, TRUE, TRUE);

	
//	marshal_parser_struct(string);
	string = NULL;
}