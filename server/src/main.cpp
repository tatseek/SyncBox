#include <CLI/CLI.hpp>
#include <spdlog/spdlog.h>

#include <cstdint>

#include "syncbox/utilities/version.hpp"

int main(int argc, char** argv) {
    CLI::App app{"SyncBox synchronization server"};
    app.set_version_flag("-V,--version", std::string{syncbox::version::semantic()});

    std::uint16_t port{8080};
    app.add_option("-p,--port", port, "HTTP listen port")->capture_default_str();

    CLI11_PARSE(app, argc, argv);

    spdlog::info("{} starting", syncbox::version::banner());
    spdlog::info("Configured listen port: {}", port);

    // M2 will attach the Boost.Beast HTTP listener here.
    spdlog::info("Server skeleton only -- no listener implemented yet (milestone M0).");
    return 0;
}
