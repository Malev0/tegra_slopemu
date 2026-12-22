/*
 * The firmware's launch blacklist (title 0400000000000828), as the JSON file
 * inside its RomFS image: reading, editing and writing it back in place.
 *
 * Plain C++, so that ounce/tools/test_blacklist_file.cpp builds without QEMU.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_BLACKLIST_FILE_H
#define UI_BLACKLIST_FILE_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace blacklist {

/* A JSON value that keeps member order, and literals as they were written. */
struct Value {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    std::string raw; /* literals, and strings with their quotes and escapes */
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> members; /* keys are raw too */

    Value *find(const char *key);
    const Value *find(const char *key) const;
    Value &member(const char *key); /* added at the end if missing */
    std::string text() const;       /* a string's contents, else empty */
};

enum class Required { None, Application, System, Other };

class List {
public:
    bool parse(const std::string &json, std::string *error);
    std::string serialize() const; /* compact */

    size_t size() const;
    std::string application_id(size_t i) const;
    std::string function_id(size_t i) const;
    std::string type(size_t i) const;
    Required required(size_t i) const; /* by the record's type */

    /* False if the record has no such number. */
    bool application_version(size_t i, uint32_t *version) const;
    bool system_version(size_t i, uint32_t version[3]) const;
    void set_application_version(size_t i, uint32_t version);
    void set_system_version(size_t i, const uint32_t version[3]);

    void remove(size_t i);
    /*
     * Appends a "Launch" record. @id is 16 hex digits, with or without "0x";
     * @version is the application version or major, minor and micro.
     */
    bool add(const std::string &id, Required required, const uint32_t version[3],
             std::string *error);

private:
    const Value &record(size_t i) const;
    Value &record(size_t i);
    Value root;
};

/* Where the single file of a RomFS image lies. */
bool find_file(const std::string &image, size_t *offset, size_t *size,
               std::string *error);

bool exists(const std::string &path);

/* The list in the image at @path. */
bool load(const std::string &path, List *list, std::string *error);

/*
 * The functions below write into the image at @override_path in place: the file
 * keeps its identity and size, as the guest holds it open. A missing override
 * is first created as a copy of @original_path, which is only ever read.
 */
bool save(const std::string &original_path, const std::string &override_path,
          const List &list, std::string *error);

/* Puts the original file back into the override. */
bool restore(const std::string &original_path, const std::string &override_path,
             std::string *error);

} // namespace blacklist

#endif
