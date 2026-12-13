// SPDX-License-Identifier: GPL-3.0-only
#include "archive_inspector_fixture.h"

#include <filesystem>
#include <fstream>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto directory = std::filesystem::u8path(argv[1]);
    const auto bytes = archive_inspector_fixture::make_tar("folder/note.txt", "safe content");
    std::ofstream output(directory / "inspection.tar", std::ios::binary | std::ios::trunc);
    if (!output) return 1;
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    return output ? 0 : 1;
}
