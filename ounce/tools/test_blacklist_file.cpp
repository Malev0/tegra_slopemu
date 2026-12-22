// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Editing the launch blacklist inside a RomFS image, on made-up data: no
 * emulator or firmware needed. From the top of the tree:
 *
 *   c++ -std=c++17 ounce/tools/test_blacklist_file.cpp ui/blacklist-file.cc \
 *       -o build/test_blacklist_file
 *   build/test_blacklist_file
 *
 * It works in a directory of its own under the system's temporary directory.
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "../../ui/blacklist-file.h"

namespace fs = std::filesystem;
using blacklist::List;
using blacklist::Required;

namespace {

#define CHECK(x)                                                              \
    do {                                                                      \
        if (!(x)) {                                                           \
            std::fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #x); \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

const char *const kJson =
    "{\r\n \"compatibility_version\": 1,\r\n \"extra\": [null, true, -1.5e3, \"a\\\"}{\"],\r\n"
    " \"version\": 10,\r\n \"records\": [\r\n"
    "  {\"application_id\": \"0x0100000000010000\", \"function_id\": \"Launch\",\r\n"
    "   \"type\": \"ApplicationUpdateRequired\", \"note\": \"kept\",\r\n"
    "   \"application\": {\"version\": 393216, \"other\": 2}},\r\n"
    "  {\"application_id\": \"0x0100000000020000\", \"function_id\": \"Launch\",\r\n"
    "   \"type\": \"SystemUpdateRequired\", \"system\": {\"major\": 20, \"minor\": 3, \"micro\": 0}},\r\n"
    "  {\"application_id\": \"0x0100000000030000\", \"function_id\": \"Launch\",\r\n"
    "   \"type\": \"Prohibited\"}\r\n ]\r\n}\r\n";

void put(std::string *s, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        *s += (char)(v >> (8 * i));
    }
}

/* Header, the file at 0x200, then the tables, holding braces on purpose. */
std::string make_image(const std::string &file)
{
    const std::string name = "blacklist.json";
    uint64_t tables = (0x200 + file.size() + 3) & ~3ull;
    uint64_t entry = 32 + ((name.size() + 3) & ~3ull);
    std::string image;
    for (uint64_t v : { (uint64_t)0x50, tables, (uint64_t)4, tables + 4, (uint64_t)24,
                        tables + 28, (uint64_t)4, tables + 32, entry, (uint64_t)0x200 }) {
        put(&image, v, 8);
    }
    image.resize(0x200);
    image += file;
    image.resize(tables);
    image += std::string(32, '}');
    put(&image, 0, 4);
    put(&image, 0xffffffff, 4);
    put(&image, 0, 8);
    put(&image, file.size(), 8);
    put(&image, 0xffffffff, 4);
    put(&image, name.size(), 4);
    image += name;
    image.resize(tables + 32 + entry);
    return image;
}

std::string read_file(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

} // namespace

int main()
{
    std::string error;
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() / ("blacklist-test-" + std::to_string(stamp));
    fs::create_directories(dir);
    std::string original = (dir / "original.romfs").string();
    std::string override_path = (dir / "override" / "list.romfs").string();

    const std::string json = kJson;
    const std::string image = make_image(json);
    std::ofstream(original, std::ios::binary) << image;

    List list;
    CHECK(blacklist::load(original, &list, &error));
    CHECK(list.size() == 3);
    CHECK(list.application_id(0) == "0x0100000000010000");
    CHECK(list.required(0) == Required::Application);
    CHECK(list.required(1) == Required::System);
    CHECK(list.required(2) == Required::None);
    uint32_t version[3];
    CHECK(list.application_version(0, &version[0]) && version[0] == 393216);
    CHECK(list.system_version(1, version) && version[0] == 20 && version[1] == 3);

    /* Order, unknown keys and literals survive. */
    std::string compact = list.serialize();
    CHECK(compact.find("{\"compatibility_version\":1,\"extra\":[null,true,-1.5e3,\"a\\\"}{\"],"
                       "\"version\":10,\"records\":[{") == 0);
    list.set_application_version(0, 7);
    const uint32_t system[3] = { 21, 0, 1 };
    list.set_system_version(1, system);
    list.remove(2);
    CHECK(!list.add("0100000000010000", Required::None, system, &error));
    CHECK(!list.add("123", Required::None, system, &error));
    CHECK(!list.add("010000000004000g", Required::None, system, &error));
    CHECK(list.add("0100000000ABC000", Required::System, system, &error));

    /* Saving creates the override, and changes only the file's bytes. */
    CHECK(blacklist::save(original, override_path, list, &error));
    std::string written = read_file(override_path);
    CHECK(written.size() == image.size());
    CHECK(written.substr(0, 0x200) == image.substr(0, 0x200));
    CHECK(written.substr(0x200 + json.size()) == image.substr(0x200 + json.size()));
    std::string text = written.substr(0x200, json.size());
    CHECK(text.substr(0, list.serialize().size()) == list.serialize());
    CHECK(text.find_first_not_of(' ', list.serialize().size()) == std::string::npos);
    CHECK(text.find("\"note\":\"kept\",\"application\":{\"version\":7,\"other\":2}") !=
          std::string::npos);
    CHECK(text.find("\"major\":21,\"minor\":0,\"micro\":1") != std::string::npos);
    CHECK(text.find("0x0100000000abc000") != std::string::npos);
    CHECK(read_file(original) == image);

    List again;
    CHECK(blacklist::load(override_path, &again, &error));
    CHECK(again.size() == 3 && again.serialize() == list.serialize());

    /* A handle opened before the write sees it, as the guest's does. */
    {
        std::ifstream held(override_path, std::ios::binary);
        held.rdbuf()->pubsetbuf(nullptr, 0);
        again.set_application_version(0, 8);
        CHECK(blacklist::save(original, override_path, again, &error));
        std::string seen(std::istreambuf_iterator<char>(held), {});
        CHECK(seen.find("\"version\":8,") != std::string::npos);
    }

    /* Too long: refused, and nothing written. */
    std::string before = read_file(override_path);
    for (int i = 0; again.serialize().size() <= json.size(); i++) {
        char id[17];
        std::snprintf(id, sizeof(id), "02000000%08x", i);
        CHECK(again.add(id, Required::None, system, &error));
    }
    CHECK(!blacklist::save(original, override_path, again, &error));
    CHECK(error.find("Does not fit") == 0);
    CHECK(read_file(override_path) == before);

    CHECK(blacklist::restore(original, override_path, &error));
    CHECK(read_file(override_path) == image);

    /* Restoring also repairs an override whose JSON is broken. */
    std::string broken = image;
    broken.replace(0x200, 8, "garbage!");
    std::ofstream(override_path, std::ios::binary) << broken;
    CHECK(!blacklist::load(override_path, &again, &error));
    CHECK(blacklist::restore(original, override_path, &error));
    CHECK(read_file(override_path) == image);

    for (const char *bad : { "", "{", "{\"records\":1}", "{\"records\":[1]}",
                             "{\"records\":[]} x", "{\"records\":[],}",
                             "{\"records\":[{\"a\":01}]}" }) {
        CHECK(!again.parse(bad, &error));
    }
    size_t offset, size;
    CHECK(!blacklist::find_file(std::string(0x50, '\0'), &offset, &size, &error));
    CHECK(!blacklist::find_file(image.substr(0, 0x300), &offset, &size, &error));

    fs::remove_all(dir);
    std::puts("blacklist file: all tests passed");
    return 0;
}
