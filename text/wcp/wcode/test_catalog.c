#include "willos/wcode/catalog.h"
#include <assert.h>
#include <string.h>

extern const will_code_catalog_t will_generated_catalog;

int main(void) {
    const will_code_catalog_t *catalog = &will_generated_catalog;
    assert(will_wcode_catalog_validate(catalog) == WILL_OK);
    assert(will_wcode_unit(catalog, 20)->provider == 2);
    assert(strcmp(will_wcode_function(catalog, 100)->symbol, "entry") == 0);
    const will_code_unit_t *closure[2] = {0};
    size_t count = 0;
    assert(will_wcode_closure(catalog, 100, 1, 1, closure, 2, &count) ==
           WILL_OK);
    assert(count == 2 && closure[0]->id == 20 && closure[1]->id == 10);
    assert(will_wcode_closure(catalog, 100, 2, 1, closure, 2, &count) ==
           WILL_ERR_STALE);
    assert(will_wcode_closure(catalog, 100, 1, 2, closure, 2, &count) ==
           WILL_ERR_UNSUPPORTED);
    assert(will_wcode_closure(catalog, 100, 1, 1, closure, 1, &count) ==
           WILL_ERR_NO_SPACE);
    assert(will_wcode_closure(catalog, 999, 1, 1, closure, 2, &count) ==
           WILL_ERR_NOT_FOUND);
    assert(count == 2 && closure[0]->id == 20 && closure[1]->id == 10);

    will_code_function_t functions[] = {catalog->functions[0],
                                        catalog->functions[1]};
    will_code_catalog_t broken = *catalog;
    broken.functions = functions;
    will_code_dependency_t dependency = {100, 1};
    functions[1].dependencies = &dependency;
    functions[1].dependency_count = 1;
    assert(will_wcode_closure(&broken, 100, 1, 1, closure, 2, &count) ==
           WILL_ERR_REJECTED);
    dependency.function = 400;
    assert(will_wcode_catalog_validate(&broken) == WILL_ERR_NOT_FOUND);
    functions[1].dependencies = NULL;
    functions[1].dependency_count = 0;
    dependency.version = 2;
    dependency.function = 200;
    functions[0].dependencies = &dependency;
    assert(will_wcode_closure(&broken, 100, 1, 1, closure, 2, &count) ==
           WILL_ERR_STALE);
}
