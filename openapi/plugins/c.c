#include <openapi/plugin.h>
extern const TSLanguage *tree_sitter_c(void);
static const oa_language_plugin provider = {
    OA_PLUGIN_ABI_V1, sizeof(oa_language_plugin), "c",
    tree_sitter_c,
    "((comment) @doc\n"
    " . (function_definition\n"
    "     declarator: (_) @name) @function)\n",
    "(identifier) @name\n"
};
OA_PLUGIN_EXPORT const oa_language_plugin *openapi_language_plugin_v1(void) {
    return &provider;
}
