#include "tree_sitter/api.h"

TSNodeObject ts_interpreter_while_stmt(TSNode node, uint64_t var_count, TSNodeObject* vars, TSTypeInfo* type_info_table) {
    TSNode condition_node = ts_node_child_by_field_name(node, "condition", strlen("condition"));
    TSNode body_node = ts_node_child_by_field_name(node, "body", strlen("body"));

    /* `break` and `continue` in the body belong to this loop. They are set up before the setjmp calls and
       not changed afterwards, so they are still valid when a longjmp comes back here. */
    jmp_buf break_buf, continue_buf;
    TSNodeObject body_vars[var_count + 2];
    uint64_t body_var_count = ts_interpreter_loop_vars(body_vars, var_count, vars, &break_buf, &continue_buf);

    // loop, left by `break`
    if (setjmp(break_buf) == 0)
    while (1) {
        // condition: an int or uint boolean value, or a pointer, which is true unless it is NULL
        if (!ts_node_is_null(condition_node)) {
            TSNodeObject condition_result = ts_interpreter_simulate(condition_node, var_count, vars, type_info_table);
            if (condition_result.type.category == TSNodeObjectTypeInt) {
                if (condition_result.value.int64 == 0) {
                    break;
                }
            } else if (condition_result.type.category == TSNodeObjectTypeUInt) {
                if (condition_result.value.uint64 == 0) {
                    break;
                }
            } else if (condition_result.type.category == TSNodeObjectTypePointer) {
                if (condition_result.value.pointer == NULL) {
                    break;
                }
            } else {
                TS_PRINTF_ERROR("Unsupported type in while loop condition: %s\n", condition_result.type.name);
            }
        }

        // body: no return value. `continue` ends the body and goes back to the condition
        if (!ts_node_is_null(body_node)) {
            if (setjmp(continue_buf) == 0) {
                ts_interpreter_simulate(body_node, body_var_count, body_vars, type_info_table);
            }
        }
    }

    // While stmt not return value, create dummy
    TSNodeObject result = {0};
    result.name = "while_stmt";
    result.node = node;
    result.type = ts_interpreter_get_type_info("void", 0, TSNodeObjectTypeUnknown);
    if (TS_NODE_COUNT_STMT_EXPR) ts_node_stmt_expr_counter[TS_NODE_WHILE]++;
    return result;
}