#include "tree_sitter/api.h"
#include <string.h>
#include <inttypes.h>

/* Single definition of the globals declared `extern` in api.h. These are
 * shared by every translation unit that includes the header. */
TSNodeObject new_variables[MAX_VARS];
uint32_t new_var_count = 0;

/* The function whose patch is running, set by the host. See api.h */
__thread const char* ts_interpreter_function_name = NULL;

/* The function that declared new_variables[i], the value of ts_interpreter_function_name at that time.
 * It is kept next to the table so that TSNodeObject does not change. A variable belongs to one function:
 * the same name in two functions takes two entries, and a lookup in one never returns the other's. */
static const char* new_variable_owners[MAX_VARS];

int ts_interpreter_find_new_variable(const char* name) {
    for (uint32_t i = 0; i < new_var_count; i++) {
        const char* owner = new_variable_owners[i];
        /* An unknown function on either side cannot be told apart from the others, so it matches as before */
        int same_function = owner == NULL || ts_interpreter_function_name == NULL ||
                            strcmp(owner, ts_interpreter_function_name) == 0;
        if (same_function && strcmp(name, new_variables[i].name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/*
    Declares one declarator of a declaration: `b`, `*p`, `c[4]` or `b = 1` of `int a, b = 1, c[4], *p;`.
    The type infos are the resolution of the type of this declarator, with the "*" of a pointer
    declarator in it.
*/
static TSNodeObject ts_interpreter_declare_declarator(TSNode rhs, TSTypeInfo decl_type_info,
                                                       TSTypeInfo element_type_info,
                                                       uint64_t var_count, TSNodeObject* vars,
                                                       TSTypeInfo* type_info_table) {
    TSNodeObjectType decl_type = decl_type_info.category;
    uint64_t decl_size = decl_type_info.size;

    TSNodeObject new_var = {0};
    if (strcmp(ts_node_type(rhs), "identifier") == 0) {
        // primitive var without init
        char* ident_name = ts_node_find_value(rhs);
        if (ident_name == NULL) {
            TS_PRINTF_ERROR("Failed to retrieve identifier name for variable declaration.\n");
        }

        new_var.name = malloc(strlen(ident_name) + 1);
        strcpy(new_var.name, ident_name);
        new_var.type = decl_type_info;
        new_var.node = rhs;
        void* ref = malloc(decl_size);
        memset(ref, 0, decl_size); // No init: initialize to zero
        new_var.reference = ref;

        /* A typedef of a pointer is declared through a plain identifier, e.g. `int_ptr p;`, so the
           category decides what the value is, not the shape of the declarator. A record is at its own
           address, the way ts_interpreter_field expects to find one. */
        new_var.array_element_type = element_type_info;
        if (decl_type == TSNodeObjectTypeInt) {
            new_var.value.int64 = 0;
        } else if (decl_type == TSNodeObjectTypeUInt) {
            new_var.value.uint64 = 0;
        } else if (decl_type == TSNodeObjectTypeDouble) {
            new_var.value.double64 = 0.0;
        } else if (decl_type == TSNodeObjectTypePointer) {
            new_var.value.pointer = NULL;
        } else if (decl_type == TSNodeObjectTypeStruct) {
            new_var.value.pointer = ref;
        } else {
            TS_PRINTF_ERROR("Unsupported variable type for declaration: %d\n", decl_type);
        }
    }
    else if (strcmp(ts_node_type(rhs), "pointer_declarator") == 0) {
        // pointer var without init
        TSNode inner_ident = ts_node_named_child(rhs, 0);
        char* ident_name = NULL;
        if (strcmp(ts_node_type(inner_ident), "identifier") == 0) {
            ident_name = ts_node_find_value(inner_ident);
        }
        if (ident_name == NULL) {
            TS_PRINTF_ERROR("Failed to retrieve identifier name for variable declaration.\n");
        }

        new_var.name = malloc(strlen(ident_name) + 1);
        strcpy(new_var.name, ident_name);
        new_var.type = decl_type_info;
        // Element type of the pointer is what it points at, so that it can be subscripted and stepped
        new_var.array_element_type = element_type_info;
        new_var.node = rhs;
        void* ref = malloc(decl_size);
        memset(ref, 0, decl_size); // No init: initialize to zero
        new_var.reference = ref;

        if (decl_type == TSNodeObjectTypePointer) {
            new_var.value.pointer = NULL;
        } else {
            TS_PRINTF_ERROR("Unsupported variable type for pointer declaration: %d\n", decl_type);
        }
    }
    else if (strcmp(ts_node_type(rhs), "array_declarator") == 0) {
        /*
            `T name[N];`. The interpreter owns the storage, so the declaration *is* the array: its
            reference are the elements, which is also what the pointer holds -- the shape a registered
            array of the program has (MetaproVarTypeArray), and what tells the two apart when a variable
            is read back (see ts_interpreter_load_variable).
        */
        TSNode name_node = ts_node_named_child(rhs, 0);
        if (strcmp(ts_node_type(name_node), "identifier") != 0) {
            // An array of arrays declares its rows through another array_declarator
            TS_PRINTF_ERROR("Unsupported array declarator: %s\n", ts_node_type(name_node));
        }
        char* ident_name = ts_node_find_value(name_node);
        if (ident_name == NULL) {
            TS_PRINTF_ERROR("Failed to retrieve identifier name for variable declaration.\n");
        }
        if (ts_node_named_child_count(rhs) < 2) {
            // `T name[]` has no length of its own; only an initializer would give it one
            TS_PRINTF_ERROR("Array declaration without a length: %s\n", ident_name);
        }
        TSNodeObject length = ts_interpreter_simulate(ts_node_named_child(rhs, 1), var_count, vars,
                                                      type_info_table);
        int64_t count;
        if (length.type.category == TSNodeObjectTypeUInt) {
            count = (int64_t)length.value.uint64;
        }
        else if (length.type.category == TSNodeObjectTypeInt) {
            count = length.value.int64;
        }
        else {
            TS_PRINTF_ERROR("Unsupported length type in the declaration of %s\n", ident_name);
        }
        if (count <= 0) {
            TS_PRINTF_ERROR("Array declaration of %s with a length of %" PRId64 "\n", ident_name, count);
        }
        uint64_t element_size = (decl_size != 0) ? decl_size : 1;
        uint64_t bytes = (uint64_t)count * element_size;
        void* ref = malloc(bytes);
        if (ref == NULL) {
            TS_PRINTF_ERROR("Cannot allocate %" PRIu64 " bytes for the declaration of %s\n", bytes,
                            ident_name);
        }
        memset(ref, 0, bytes); // No initializer: the elements start at zero rather than at garbage

        new_var.name = malloc(strlen(ident_name) + 1);
        strcpy(new_var.name, ident_name);
        new_var.node = rhs;
        new_var.array_element_type = decl_type_info;
        // As wide as all of its elements together, which is what a `sizeof` of it answers
        new_var.type = ts_interpreter_get_pointer_type_info(decl_type_info);
        new_var.type.size = (uint32_t)bytes;
        new_var.value.pointer = ref;
        new_var.reference = ref;
    }
    else if (strcmp(ts_node_type(rhs), "init_declarator") == 0) {
        // primitive var with init
        TSNode name_node = ts_node_named_child(rhs, 0);
        TSNode value_node = ts_node_named_child(rhs, 1);
        char* ident_name = NULL;
        if (strcmp(ts_node_type(name_node), "identifier") == 0) {
            ident_name = ts_node_find_value(name_node);
        } else if (strcmp(ts_node_type(name_node), "pointer_declarator") == 0) {
            TSNode inner_ident = ts_node_named_child(name_node, 0);
            if (strcmp(ts_node_type(inner_ident), "identifier") == 0) {
                ident_name = ts_node_find_value(inner_ident);
            }
        }
        if (ident_name == NULL) {
            TS_PRINTF_ERROR("Failed to retrieve identifier name for variable declaration.\n");
        }

        new_var.name = malloc(strlen(ident_name) + 1);
        strcpy(new_var.name, ident_name);
        new_var.type = decl_type_info;
        // element_type_info is what the pointer points at, and unknown when this is not a pointer
        new_var.array_element_type = element_type_info;
        new_var.node = rhs;
        void* ref = malloc(decl_size);
        memset(ref, 0, decl_size);
        TSNodeObject init = ts_interpreter_simulate(value_node, var_count, vars, type_info_table); // Initializer
        /* The declared width, not eight bytes: the storage is malloc(decl_size), so a wider store
         * would run past a `char` or `int` variable's own allocation. Reads take the same width
         * (see ts_interpreter_load_variable). */
        if (init.type.category == TSNodeObjectTypeInt || init.type.category == TSNodeObjectTypeUInt ||
                init.type.category == TSNodeObjectTypeDouble) {
            long double number = (init.type.category == TSNodeObjectTypeInt)
                    ? (long double)init.value.int64
                    : (init.type.category == TSNodeObjectTypeUInt) ? (long double)init.value.uint64
                                                                   : init.value.double64;
            switch (decl_type) {
                case TSNodeObjectTypeInt:
                    switch (decl_size) {
                        case 1: *(int8_t*)ref = (int8_t)number; break;
                        case 2: *(int16_t*)ref = (int16_t)number; break;
                        case 4: *(int32_t*)ref = (int32_t)number; break;
                        case 8: *(int64_t*)ref = (int64_t)number; break;
                        default: TS_PRINTF_ERROR("Unsupported int size in declaration: %" PRIu64 "\n", decl_size);
                    }
                    break;
                case TSNodeObjectTypeUInt:
                    switch (decl_size) {
                        case 1: *(uint8_t*)ref = (uint8_t)number; break;
                        case 2: *(uint16_t*)ref = (uint16_t)number; break;
                        case 4: *(uint32_t*)ref = (uint32_t)number; break;
                        case 8: *(uint64_t*)ref = (uint64_t)number; break;
                        default: TS_PRINTF_ERROR("Unsupported uint size in declaration: %" PRIu64 "\n", decl_size);
                    }
                    break;
                case TSNodeObjectTypeDouble:
                    switch (decl_size) {
                        case 4: *(float*)ref = (float)number; break;
                        case 8: *(double*)ref = (double)number; break;
                        case 16: *(long double*)ref = number; break;
                        default: TS_PRINTF_ERROR("Unsupported double size in declaration: %" PRIu64 "\n", decl_size);
                    }
                    break;
                default:
                    TS_PRINTF_ERROR("Unsupported declared type for a number initializer.\n");
            }
        } else if (init.type.category == TSNodeObjectTypePointer) {
            *(void**)ref = init.value.pointer;
        } else if (init.type.category == TSNodeObjectTypeStruct) {
            /* A record is copied whole, as far as both sides have room for: its value is its address,
               so there is no number to convert */
            uint64_t copied = (decl_size < init.type.size) ? decl_size : init.type.size;
            if (init.reference != NULL && copied > 0) {
                memcpy(ref, init.reference, copied);
            }
        } else if (init.type.category == TSNodeObjectTypeString) {
            // String literal initializer
            *(char**)ref = init.value.pointer;
        } else {
            TS_PRINTF_ERROR("Unsupported initializer type for variable declaration: %d\n", init.type.category);
        }
        new_var.reference = ref;

        if (decl_type == TSNodeObjectTypeInt) {
            new_var.value.int64 = init.value.int64;
        } else if (decl_type == TSNodeObjectTypeUInt) {
            new_var.value.uint64 = init.value.uint64;
        } else if (decl_type == TSNodeObjectTypeDouble) {
            new_var.value.double64 = init.value.double64;
        } else if (decl_type == TSNodeObjectTypePointer) {
            new_var.value.pointer = init.value.pointer;
        } else if (decl_type == TSNodeObjectTypeStruct) {
            new_var.value.pointer = ref; // A record is at its own address
        }
    }

    /* A declarator no branch above knew leaves the object as it was zeroed. Storing it would put a
       nameless variable in the table, and the next name lookup would run strcmp() against NULL. */
    if (new_var.name == NULL) {
        TS_PRINTF_ERROR("Unsupported declarator in a variable declaration: %s\n", ts_node_type(rhs));
    }
    if (TS_NODE_COUNT_STMT_EXPR) ts_node_stmt_expr_counter[TS_NODE_VAR_DECL]++;

    int existing = ts_interpreter_find_new_variable(new_var.name);
    if (existing >= 0) {
        // Overwrite
        free((void*)new_variables[existing].reference);
        new_variables[existing] = new_var;
        return new_var;
    }

    if (new_var_count >= MAX_VARS) {
        TS_PRINTF_ERROR("Exceeded maximum number of new variables: %d\n", MAX_VARS);
    }
    new_variable_owners[new_var_count] = ts_interpreter_function_name;
    new_variables[new_var_count++] = new_var;
    return new_var;
}

/*
    Whether a declarator declares a pointer. This is the test ts_add_value() applies to the first
    declarator of a declaration to decide whether the type of the declaration gets a "*".
*/
static int ts_interpreter_declarator_is_pointer(TSNode declarator) {
    const char* type = ts_node_type(declarator);
    if (strcmp(type, "pointer_declarator") == 0) {
        return 1;
    }
    if (strcmp(type, "init_declarator") == 0 && ts_node_named_child_count(declarator) > 1) {
        return strcmp(ts_node_type(ts_node_named_child(declarator, 0)), "pointer_declarator") == 0;
    }
    return 0;
}

TSNodeObject ts_interpreter_var_decl(TSNode node, uint64_t var_count, TSNodeObject* vars, TSTypeInfo* type_info_table) {
    /*
        The (category, width) of the declared type, and of what it points at when it is a pointer. A
        type of the program resolves through the type info, so a declaration of one of its typedefs or
        records works the same as one of a built-in type. The value of a declaration node carries the
        "*" of a pointer declarator, see ts_add_value(), but only when the FIRST declarator is a
        pointer. In `int *p, n;` and `int n, *p;` the star therefore says nothing about the other
        declarators, so the type of every declarator is made from the base type and its own declarator.
    */
    const char* type_text = ts_node_find_value(node);
    TSTypeInfo decl_type_info;
    TSTypeInfo element_type_info;
    if (!ts_interpreter_resolve_type(type_text, type_info_table, &decl_type_info, &element_type_info)) {
        TS_PRINTF_ERROR("Unsupported variable declaration type: %s\n",
                        type_text ? type_text : "(null)");
    }

    /*
        `int a, b = 1;` has one child with the field name "declarator" per variable, and
        ts_node_child_by_field_name() only gives the first of them.
    */
    uint32_t declarator_count = 0;
    for (uint32_t i = 0, n = ts_node_child_count(node); i < n; i++) {
        const char* field = ts_node_field_name_for_child(node, i);
        if (field != NULL && strcmp(field, "declarator") == 0) {
            declarator_count++;
        }
    }
    if (declarator_count == 0) {
        // ts_node_type() on a node that does not exist would read garbage
        TS_PRINTF_ERROR("Variable declaration without a declarator: %s\n",
                        type_text ? type_text : "(null)");
    }

    // The type without the "*" ts_add_value() put there for a pointer first declarator
    size_t type_length = strlen(type_text);
    int text_has_star = type_length > 0 && type_text[type_length - 1] == '*';
    size_t base_length = text_has_star ? type_length - 1 : type_length;

    TSNodeObject last = {0};
    for (uint32_t i = 0, n = ts_node_child_count(node); i < n; i++) {
        const char* field = ts_node_field_name_for_child(node, i);
        if (field == NULL || strcmp(field, "declarator") != 0) {
            continue;
        }
        TSNode declarator = ts_node_child(node, i);
        const char* declarator_type_text = type_text;
        TSTypeInfo declarator_type_info = decl_type_info;
        TSTypeInfo declarator_element_type_info = element_type_info;
        int is_pointer = ts_interpreter_declarator_is_pointer(declarator);
        if (declarator_count > 1 && is_pointer != text_has_star) {
            // A pointer among plain variables or the reverse: the text of the declaration is not its type
            size_t length = base_length + (is_pointer ? 1 : 0);
            char* text = malloc(length + 1);
            memcpy(text, type_text, base_length);
            if (is_pointer) {
                text[base_length] = '*';
            }
            text[length] = '\0';
            if (!ts_interpreter_resolve_type(text, type_info_table, &declarator_type_info,
                                             &declarator_element_type_info)) {
                TS_PRINTF_ERROR("Unsupported variable declaration type: %s\n", text);
            }
            declarator_type_text = text;
        }
        last = ts_interpreter_declare_declarator(declarator, declarator_type_info,
                                                 declarator_element_type_info, var_count, vars,
                                                 type_info_table);
        if (declarator_type_text != type_text) {
            free((void*)declarator_type_text); // The type infos hold their own copy of the name
        }
    }
    return last;
}
