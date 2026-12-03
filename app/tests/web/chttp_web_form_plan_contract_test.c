#include <tinytest.h>

#include <stdlib.h>
#include <string.h>

spec("Web form plan source contract") {
    static char *source;
    before_each() {
        source = tt_read_file("app/src/chttp_web_form_plan.c", NULL);
        check_not_null(source);
    }
    after_each() { free(source); }

    it("binds inputs through the generated DataBind plan") {
        check_contains(source, "data_bind_http_method_plan_binding");
        check_contains(source, "data_bind_binding_plan_bind_inputs");
        check_contains(source, "DataBindBindingProvider");
        check_contains(source, "entry->address.name");
    }
    it("avoids the compatibility schema bridge") {
        check_null(strstr(source, "data_bind_create_from_text"));
        check_null(strstr(source, "data_bind_create_from_file"));
        check_null(strstr(source, "json_storage"));
        check_null(strstr(source, "chttp_web_json_writer"));
    }
}
