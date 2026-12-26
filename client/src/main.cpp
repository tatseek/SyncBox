#include <CLI/CLI.hpp>
#include <spdlog/spdlog.h>

#include <string>

#include "syncbox/utilities/version.hpp"

int main(int argc, char** argv) {
    CLI::App app{"SyncBox synchronization client"};
    app.set_version_flag("-V,--version", std::string{syncbox::version::semantic()});

    std::string root;
    app.add_option("-r,--root", root, "Local directory to synchronize (sync root)")
        ->check(CLI::ExistingDirectory);

    CLI11_PARSE(app, argc, argv);

    spdlog::info("{} starting", syncbox::version::banner());

    if (root.empty()) {
        spdlog::warn("No sync root configured. Pass --root <directory>.");
    } else {
        spdlog::info("Sync root: {}", root);
    }

    // M1 will attach the filesystem scanner and watcher here.
    spdlog::info("Client skeleton only -- no synchronization implemented yet (milestone M0).");
    return 0;
}
