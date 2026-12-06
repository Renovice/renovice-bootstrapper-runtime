#include "../../renovice/export_hook_core.hpp"
#include <cassert>
#include <cstring>
#include <iostream>

int main()
{
    using namespace renovice::export_hook;

    assert(is_valid_export_name("ActivateAbility", 15));
    assert(is_valid_export_name("_helper_1", 9));
    assert(!is_valid_export_name("", 0));
    assert(!is_valid_export_name(nullptr, 5));
    assert(!is_valid_export_name("123bad", 6));
    assert(!is_valid_export_name("bad.name", 8));
    assert(!is_valid_export_name("bad name", 8));

    char too_long[max_export_name_length + 2];
    std::memset(too_long, 'a', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';
    assert(!is_valid_export_name(too_long, max_export_name_length + 1));
    assert(is_valid_export_name(too_long, max_export_name_length));

    assert(export_hook_table_shape_valid(false, false, 0, false));
    assert(export_hook_table_shape_valid(true, true, 0, true));
    assert(export_hook_table_shape_valid(true, true, max_export_hooks_per_addon, true));
    assert(!export_hook_table_shape_valid(true, false, 1, true));
    assert(!export_hook_table_shape_valid(true, true, max_export_hooks_per_addon + 1, true));
    assert(!export_hook_table_shape_valid(true, true, 2, false));

    assert(clamp_wrapper_count(0) == 0);
    assert(clamp_wrapper_count(4) == 4);
    assert(clamp_wrapper_count(999) == max_export_wrappers_per_call);

    std::cout << "EXPORT_HOOK_CORE PASS\n";
    return 0;
}
