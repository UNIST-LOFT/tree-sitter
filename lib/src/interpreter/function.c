#include "tree_sitter/api.h"
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include <inttypes.h>
#include <ffi.h>

TSNodeObject ts_interpreter_function(TSNode node, uint64_t var_count, TSNodeObject* vars, TSTypeInfo* type_info_table) {
    if (strcmp(ts_node_type(node), "call_expression") != 0) {
        TS_PRINTF_ERROR("Node is not a call_expression: %s\n", ts_node_type(node));
    }
    TSNodeObject obj = {0};
    TSNode callee_node = ts_node_named_child(node, 0);
    const char* func_name = ts_node_find_value(callee_node);

    TSNodeObject found = {0};
    int exists = 0;

    if (func_name != NULL) {
        obj.name = malloc(strlen(func_name)+1);
        strcpy(obj.name, func_name); // Copy function name

        /*
            The function to call. A variable holding it comes first, so that a function pointer the program
            passes around is called through the value it currently holds. Otherwise the host resolves the name
            in the program itself, which is how a function whose address the program never takes is reached:
            nothing registered it, so there is no variable to find.
        */
        for (size_t i = 0; i < var_count; i++) {
            if (strcmp(vars[i].name, obj.name) == 0) {
                found = vars[i];
                exists = 1;
                break;
            }
        }
        if (!exists && ts_interpreter_resolve_function != NULL) {
            exists = ts_interpreter_resolve_function(obj.name, &found);
        }
        if (!exists) {
            // Either the program has no such function, or it has one that nothing emitted, e.g. an unused
            // static function
            TS_PRINTF_ERROR("Function %s not found in variables and not in the program\n", obj.name);
        }
    }
    else {
        /*
            The callee is not a plain name but a computed expression -- most commonly a field
            expression, e.g. `ctx->read_packet(...)`, where the function pointer lives in a struct
            field rather than in a variable of its own (ts_node_find_value() only stores a value for
            identifier-like leaves, so a field_expression, a parenthesized dereference `(*fp)(...)`,
            etc. all read back NULL here). There being no name, the callee is evaluated directly, the
            same way any other subexpression is; it errors out on its own (unsupported node type,
            field not found, ...) if it cannot be.
        */
        found = ts_interpreter_simulate(callee_node, var_count, vars, type_info_table);
        if (found.type.category == TSNodeObjectTypePointer) {
            found.type.category = TSNodeObjectTypeFunctionPointer;
        }
        exists = 1;
        const char* placeholder = "(computed function pointer)";
        obj.name = malloc(strlen(placeholder)+1);
        strcpy(obj.name, placeholder);
    }

    TSNodeObject args[10]; // Max 10 arguments
    TSNode arg_list = ts_node_named_child(node,1);
    uint32_t arg_count = ts_node_named_child_count(arg_list);
    for (size_t i = 0; i < arg_count; i++) {
        TSNode arg_node = ts_node_named_child(arg_list, i);
        args[i] = ts_interpreter_simulate(arg_node, var_count, vars, type_info_table);
    }

    switch (found.type.category) {
        case TSNodeObjectTypeFunctionVoid:
            // Void type will not be used
            obj.type = ts_interpreter_get_type_info("void", 0, TSNodeObjectTypeInt);
            obj.value.int64 = 0;
            break;
        case TSNodeObjectTypeFunctionInt:
            obj.type = ts_interpreter_get_type_info("int", sizeof(int32_t), TSNodeObjectTypeInt);
            break;
        case TSNodeObjectTypeFunctionUInt:
            obj.type = ts_interpreter_get_type_info("unsigned int", sizeof(uint32_t), TSNodeObjectTypeUInt);
            break;
        case TSNodeObjectTypeFunctionPointer:
            /* The function was registered with the type it returns a pointer to, which the result needs
               to be subscripted and to have its fields reached. A function whose return type the type
               info does not name keeps the bare void*, which steps by bytes. */
            obj.array_element_type = found.array_element_type;
            if (obj.array_element_type.name[0] != '\0') {
                obj.type = ts_interpreter_get_pointer_type_info(obj.array_element_type);
            }
            else {
                obj.type = ts_interpreter_get_type_info("void*", sizeof(void*), TSNodeObjectTypePointer);
            }
            break;
        default:
            TS_PRINTF_ERROR("Unknown function return type: %d\n", found.type.category);
    }

    // Prepare ffi
    ffi_type* arg_types[10];
    void* arg_values[10];
    for (size_t i = 0; i < arg_count; i++) {
        switch (args[i].type.category) {
            case TSNodeObjectTypeInt:
                /* The width of the argument itself. array_element_type describes what a pointer
                 * points at, so reading it here made an integer's width depend on a field that is
                 * meaningless for it: `gf_realloc(payload, total_len + 1)` asked for 258 & 0xFF = 2
                 * bytes whenever that field happened to hold 1. */
                switch (args[i].type.size) {
                    case 1: arg_types[i] = &ffi_type_sint8; break;
                    case 2: arg_types[i] = &ffi_type_sint16; break;
                    case 4: arg_types[i] = &ffi_type_sint32; break;
                    case 8: arg_types[i] = &ffi_type_sint64; break;
                    default:
                        TS_PRINTF_ERROR("Unsupported int size: %" PRIu32 "\n", args[i].type.size);
                }
                arg_values[i] = &args[i].value.int64;
                break;
            case TSNodeObjectTypeUInt:
                // The width of the argument itself; see the signed case above
                switch (args[i].type.size) {
                    case 1: arg_types[i] = &ffi_type_uint8; break;
                    case 2: arg_types[i] = &ffi_type_uint16; break;
                    case 4: arg_types[i] = &ffi_type_uint32; break;
                    case 8: arg_types[i] = &ffi_type_uint64; break;
                    default:
                        TS_PRINTF_ERROR("Unsupported uint size: %" PRIu32 "\n", args[i].type.size);
                }
                arg_values[i] = &args[i].value.uint64;
                break;
            case TSNodeObjectTypeDouble:
                if (args[i].type.size == 4)
                    arg_types[i] = &ffi_type_float;
                else if (args[i].type.size == 8)
                    arg_types[i] = &ffi_type_double;
                else
                    TS_PRINTF_ERROR("Unsupported double size: %" PRIu32 "\n", args[i].type.size);
                arg_values[i] = &args[i].value.double64;
                break;
            case TSNodeObjectTypePointer:
                arg_types[i] = &ffi_type_pointer;
                arg_values[i] = &args[i].value.pointer;
                break;
            case TSNodeObjectTypeString:
                arg_types[i] = &ffi_type_pointer;
                arg_values[i] = &args[i].name;
                break;
            default:
                TS_PRINTF_ERROR("Unsupported argument type: %s\n", args[i].name);
        }
    }

    ffi_cif cif;
    ffi_type* ret_type;
    switch (obj.type.category) {
        case TSNodeObjectTypeInt:
            ret_type = &ffi_type_sint64;
            break;
        case TSNodeObjectTypeUInt:
            ret_type = &ffi_type_uint64;
            break;
        case TSNodeObjectTypePointer:
            ret_type = &ffi_type_pointer;
            break;
        default:
            ret_type = &ffi_type_void;
            break;
    }
    ffi_status status = ffi_prep_cif(&cif, FFI_DEFAULT_ABI, arg_count, ret_type, arg_types);
    if (status != FFI_OK) {
        TS_PRINTF_ERROR("ffi_prep_cif failed: %d\n", status);
    }

    /* The called function may run a patch of its own, which sets the name of the running function to its own.
       This patch goes on in its function afterwards, so its variables must be found again. */
    const char* calling_function_name = ts_interpreter_function_name;

    // Call the function
    switch (obj.type.category) {
        case TSNodeObjectTypeInt: {
            int64_t ret;
            ffi_call(&cif, FFI_FN(found.value.int_func), &ret, arg_values);
            obj.value.int64 = ret;
            obj.reference = malloc(sizeof(int64_t));
            *((int64_t*)obj.reference) = ret;
            break;
        }
        case TSNodeObjectTypeUInt: {
            uint64_t ret;
            ffi_call(&cif, FFI_FN(found.value.uint_func), &ret, arg_values);
            obj.value.uint64 = ret;
            obj.reference = malloc(sizeof(uint64_t));
            *((uint64_t*)obj.reference) = ret;
            break;
        }
        case TSNodeObjectTypePointer: {
            void* ret;
            ffi_call(&cif, FFI_FN(found.value.pointer_func), &ret, arg_values);
            obj.value.pointer = ret;
            obj.array_element_type = found.array_element_type;
            obj.reference = malloc(sizeof(void*));
            *((void**)obj.reference) = ret;
            break;
        }
        case TSNodeObjectTypeFunctionVoid: {
            ffi_call(&cif, FFI_FN(found.value.void_func), NULL, arg_values);
            obj.value.int64 = 0; // Void return
            break;
        }
        default:
            TS_PRINTF_ERROR("Unsupported function return type in call: %d\n", obj.type.category);
    }
    ts_interpreter_function_name = calling_function_name;
    if (TS_NODE_COUNT_STMT_EXPR) ts_node_stmt_expr_counter[TS_NODE_FUNCTION_CALL]++;

    return obj;
}
