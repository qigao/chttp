#include <tinytest.hpp>

#include <fstream>
#include <iterator>
#include <regex>
#include <string>

static std::string read_source(const char *path) {
    std::ifstream input(path);
    input.exceptions(std::ios::badbit | std::ios::failbit);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

spec("Retained CNet send source contract") {
    it("uses retained sends in each production transport") {
        const std::regex copied_send(R"(\bcnet_send(_and_close)?\()");
        for (const char *path : {"http_server/src/chttp_server.c",
                                 "http_client/src/chttp_client.c",
                                 "http_client/src/chttp_h2_session.c",
                                 "http_client/src/chttp_websocket_client.c",
                                 "http_client/src/chttp_websocket_pool.c"}) {
            const auto source = read_source(path);
            check_false(std::regex_search(source, copied_send));
            check_true(source.find("chttp_cnet_retained_") != std::string::npos);
        }
    }
    it("retains buffer ownership through the shared CNet helpers") {
        const auto source = read_source("http_common/http/chttp_cnet_retained.h");
        for (const char *marker : {"cnet_send_buffer(", "cnet_send_buffer_and_close(",
                                   "cnet_send_slice(", "mem_wrap_external(",
                                   "mem_buffer_ref_count("}) {
            check_true(source.find(marker) != std::string::npos);
        }
    }
}
