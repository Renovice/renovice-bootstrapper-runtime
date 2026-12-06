#include "../../renovice/module_api_core.hpp"

#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>

using namespace renovice::module_api;

static int failures = 0;

static void check(bool condition, const char* label)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << label << "\n";
		++failures;
	}
}

int main()
{
	// 1. parse_content_key + format_content_key
	std::uint64_t key = 0;
	check(parse_content_key("f3c9d2fc27db2344", 16, key), "valid 16-hex lowercase key");
	check(key == 0xf3c9d2fc27db2344ull, "parsed exact 64-bit value");
	char formatted[17]{};
	format_content_key(key, formatted);
	check(std::strcmp(formatted, "f3c9d2fc27db2344") == 0, "format_content_key round-trip");

	check(!parse_content_key("F3C9D2FC27DB2344", 16, key), "reject uppercase hex");
	check(!parse_content_key("f3c9d2fc27db234", 15, key), "reject 15-char key");
	check(!parse_content_key("f3c9d2fc27db23440", 17, key), "reject 17-char key");
	check(!parse_content_key("f3c9d2fc27db234g", 16, key), "reject non-hex char");
	check(!parse_content_key(nullptr, 16, key), "reject null pointer");

	// 2. parse_proto_id (0..=65535; Luau bytecode post-order puts first child at proto 0)
	std::int32_t pid = -1;
	check(parse_proto_id(0.0f, pid) && pid == 0, "accept proto 0");
	check(parse_proto_id(1.0f, pid) && pid == 1, "accept proto 1");
	check(parse_proto_id(14.0f, pid) && pid == 14, "accept proto 14");
	check(parse_proto_id(65535.0f, pid) && pid == 65535, "accept proto 65535");
	check(!parse_proto_id(-1.0f, pid), "reject negative proto");
	check(!parse_proto_id(1.5f, pid), "reject fractional proto");
	check(!parse_proto_id(65536.0f, pid), "reject out-of-range proto");
	check(!parse_proto_id(std::numeric_limits<float>::quiet_NaN(), pid), "reject NaN");
	check(!parse_proto_id(std::numeric_limits<float>::infinity(), pid), "reject Inf");

	// 3. resolve_child_proto_id (excludes root_address, allows child bytecode_id 0)
	const ProtoAddressBinding bindings[] = {
		{0x1000, 0},
		{0x2000, 1},
		{0x3000, 14},
		{0x4000, 16},
	};
	check(resolve_child_proto_id(0x4000, 0x4000, bindings, 4) == -1, "reject root proto address");
	check(resolve_child_proto_id(0x1000, 0x4000, bindings, 4) == 0, "resolve child proto 0");
	check(resolve_child_proto_id(0x2000, 0x4000, bindings, 4) == 1, "resolve child proto 1");
	check(resolve_child_proto_id(0x3000, 0x4000, bindings, 4) == 14, "resolve child proto 14");
	check(resolve_child_proto_id(0x9999, 0x4000, bindings, 4) == -1, "reject unknown proto");

	// 4. record_unique_capture_id
	std::int32_t ids[3]{};
	std::size_t count = 0;
	check(record_unique_capture_id(0, ids, count, 3) && count == 1, "append 0");
	check(!record_unique_capture_id(0, ids, count, 3) && count == 1, "dedup 0");
	check(record_unique_capture_id(14, ids, count, 3) && count == 2, "append 14");
	check(record_unique_capture_id(2, ids, count, 3) && count == 3, "append 2");
	check(!record_unique_capture_id(3, ids, count, 3) && count == 3, "enforce capacity bound");
	check(!record_unique_capture_id(-1, ids, count, 3), "reject negative proto");

	if (failures != 0)
	{
		std::cerr << "MODULE_API_CORE FAIL failures=" << failures << "\n";
		return 1;
	}
	std::cout << "MODULE_API_CORE PASS\n";
	return 0;
}
