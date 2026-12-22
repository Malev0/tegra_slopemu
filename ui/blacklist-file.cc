/*
 * The firmware's launch blacklist: JSON and RomFS image handling.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "blacklist-file.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#ifndef O_BINARY
#define O_BINARY 0
#endif

namespace blacklist {

namespace {

constexpr int kMaxDepth = 64;
constexpr size_t kMaxImage = 16 * 1024 * 1024;

struct Parser {
    const std::string &s;
    size_t pos;

    explicit Parser(const std::string &text) : s(text), pos(0) {}

    void space()
    {
        while (pos < s.size() && std::strchr(" \t\r\n", s[pos]) && s[pos]) {
            pos++;
        }
    }

    bool eat(char c)
    {
        space();
        if (pos < s.size() && s[pos] == c) {
            pos++;
            return true;
        }
        return false;
    }

    bool digits()
    {
        size_t start = pos;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            pos++;
        }
        return pos > start;
    }

    bool number()
    {
        if (pos < s.size() && s[pos] == '-') {
            pos++;
        }
        if (pos < s.size() && s[pos] == '0') {
            pos++;
        } else if (!digits()) {
            return false;
        }
        if (pos < s.size() && s[pos] == '.') {
            pos++;
            if (!digits()) {
                return false;
            }
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            pos++;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
                pos++;
            }
            if (!digits()) {
                return false;
            }
        }
        return true;
    }

    bool string(std::string *raw)
    {
        space();
        size_t start = pos;
        if (pos >= s.size() || s[pos] != '"') {
            return false;
        }
        for (pos++; pos < s.size(); pos++) {
            unsigned char c = s[pos];
            if (c == '"') {
                pos++;
                *raw = s.substr(start, pos - start);
                return true;
            }
            if (c < 0x20) {
                return false;
            }
            if (c != '\\') {
                continue;
            }
            if (++pos >= s.size() || !s[pos] || !std::strchr("\"\\/bfnrtu", s[pos])) {
                return false;
            }
            if (s[pos] == 'u') {
                for (int i = 0; i < 4; i++) {
                    if (++pos >= s.size() || !s[pos] ||
                        !std::strchr("0123456789abcdefABCDEF", s[pos])) {
                        return false;
                    }
                }
            }
        }
        return false;
    }

    bool value(Value *out, int depth)
    {
        space();
        if (pos >= s.size() || depth > kMaxDepth) {
            return false;
        }
        char c = s[pos];
        if (c == '{') {
            pos++;
            out->type = Value::Object;
            if (eat('}')) {
                return true;
            }
            do {
                std::string key;
                Value v;
                if (!string(&key) || !eat(':') || !value(&v, depth + 1)) {
                    return false;
                }
                out->members.emplace_back(std::move(key), std::move(v));
            } while (eat(','));
            return eat('}');
        }
        if (c == '[') {
            pos++;
            out->type = Value::Array;
            if (eat(']')) {
                return true;
            }
            do {
                Value v;
                if (!value(&v, depth + 1)) {
                    return false;
                }
                out->items.push_back(std::move(v));
            } while (eat(','));
            return eat(']');
        }
        if (c == '"') {
            out->type = Value::String;
            return string(&out->raw);
        }
        for (const char *word : { "true", "false", "null" }) {
            if (s.compare(pos, std::strlen(word), word) == 0) {
                out->type = *word == 'n' ? Value::Null : Value::Bool;
                out->raw = word;
                pos += std::strlen(word);
                return true;
            }
        }
        size_t start = pos;
        if (!number()) {
            return false;
        }
        out->type = Value::Number;
        out->raw = s.substr(start, pos - start);
        return true;
    }
};

void write_value(const Value &v, std::string *out)
{
    const char *separator = "";
    switch (v.type) {
    case Value::Object:
        *out += '{';
        for (const auto &m : v.members) {
            *out += separator;
            *out += m.first;
            *out += ':';
            write_value(m.second, out);
            separator = ",";
        }
        *out += '}';
        break;
    case Value::Array:
        *out += '[';
        for (const Value &item : v.items) {
            *out += separator;
            write_value(item, out);
            separator = ",";
        }
        *out += ']';
        break;
    case Value::Null:
        *out += "null";
        break;
    default:
        *out += v.raw;
        break;
    }
}

Value string_value(const std::string &text)
{
    Value v;
    v.type = Value::String;
    v.raw = "\"" + text + "\"";
    return v;
}

Value number_value(uint32_t n)
{
    Value v;
    v.type = Value::Number;
    v.raw = std::to_string(n);
    return v;
}

bool read_number(const Value *v, uint32_t *out)
{
    if (!v || v->type != Value::Number) {
        return false;
    }
    uint64_t n = 0;
    for (char c : v->raw) {
        if (c < '0' || c > '9') {
            return false;
        }
        n = n * 10 + (c - '0');
        if (n > UINT32_MAX) {
            return false;
        }
    }
    *out = (uint32_t)n;
    return true;
}

const char *const kSystemParts[3] = { "major", "minor", "micro" };

bool fail(std::string *error, const std::string &message)
{
    if (error) {
        *error = message;
    }
    return false;
}

void make_directory(const std::string &path)
{
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0777);
#endif
}

bool read_all(const std::string &path, std::string *out, std::string *error)
{
    int fd = open(path.c_str(), O_RDONLY | O_BINARY);
    if (fd < 0) {
        return fail(error, "Cannot open " + path + ": " + std::strerror(errno));
    }
    out->clear();
    char buffer[65536];
    int n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0 && out->size() <= kMaxImage) {
        out->append(buffer, n);
    }
    close(fd);
    if (n != 0) {
        return fail(error, "Cannot read " + path);
    }
    return true;
}

/* One write call over the bytes at @offset; nothing else of the file changes. */
bool write_at(const std::string &path, size_t offset, const std::string &data,
              std::string *error)
{
    int fd = open(path.c_str(), O_WRONLY | O_BINARY);
    if (fd < 0) {
        return fail(error, "Cannot open " + path + " for writing: " + std::strerror(errno));
    }
    bool ok = lseek(fd, (long)offset, SEEK_SET) == (long)offset &&
              write(fd, data.data(), data.size()) == (int)data.size();
    ok = close(fd) == 0 && ok;
    return ok || fail(error, "Writing " + path + " failed");
}

/* Only the override's creation writes a whole file; it is then renamed in. */
bool create_override(const std::string &original_path,
                     const std::string &override_path, std::string *error)
{
    if (exists(override_path)) {
        return true;
    }
    std::string image;
    if (!read_all(original_path, &image, error)) {
        return false;
    }
    size_t slash = override_path.find_last_of("/\\");
    if (slash != std::string::npos) {
        make_directory(override_path.substr(0, slash)); /* may exist */
    }
    std::string temp = override_path + ".tmp";
    int fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666);
    bool ok = fd >= 0 &&
              write(fd, image.data(), image.size()) == (int)image.size();
    ok = (fd < 0 || close(fd) == 0) && ok;
    ok = ok && std::rename(temp.c_str(), override_path.c_str()) == 0;
    if (!ok) {
        std::remove(temp.c_str());
        return fail(error, "Cannot create " + override_path);
    }
    return true;
}

/* @json into the override's file, padded with spaces to its length. */
bool write_json(const std::string &original_path, const std::string &override_path,
                std::string json, std::string *error)
{
    std::string image;
    size_t offset, size;
    if (!create_override(original_path, override_path, error) ||
        !read_all(override_path, &image, error) ||
        !find_file(image, &offset, &size, error)) {
        return false;
    }
    if (json.size() > size) {
        return fail(error, "Does not fit: the list needs " + std::to_string(json.size()) +
                    " bytes and the image holds " + std::to_string(size) +
                    ". Remove some records.");
    }
    json.resize(size, ' ');
    List check;
    if (!check.parse(json, error)) {
        return false;
    }
    return write_at(override_path, offset, json, error);
}

uint64_t le(const std::string &s, size_t offset, int bytes)
{
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; i--) {
        v = v << 8 | (unsigned char)s[offset + i];
    }
    return v;
}

} // namespace

bool exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

const Value *Value::find(const char *key) const
{
    std::string wanted = std::string("\"") + key + "\"";
    for (const auto &m : members) {
        if (m.first == wanted) {
            return &m.second;
        }
    }
    return nullptr;
}

Value *Value::find(const char *key)
{
    return const_cast<Value *>(static_cast<const Value *>(this)->find(key));
}

Value &Value::member(const char *key)
{
    if (Value *v = find(key)) {
        return *v;
    }
    members.emplace_back(std::string("\"") + key + "\"", Value());
    return members.back().second;
}

std::string Value::text() const
{
    return type == String ? raw.substr(1, raw.size() - 2) : std::string();
}

bool List::parse(const std::string &json, std::string *error)
{
    Parser parser(json);
    Value v;
    bool ok = parser.value(&v, 0);
    parser.space();
    if (!ok || parser.pos != json.size()) {
        return fail(error, "Invalid JSON at byte " + std::to_string(parser.pos));
    }
    const Value *records = v.find("records");
    if (!records || records->type != Value::Array) {
        return fail(error, "The JSON has no \"records\" array");
    }
    for (const Value &r : records->items) {
        if (r.type != Value::Object) {
            return fail(error, "A record is not an object");
        }
    }
    root = std::move(v);
    return true;
}

std::string List::serialize() const
{
    std::string out;
    write_value(root, &out);
    return out;
}

size_t List::size() const
{
    const Value *records = root.find("records");
    return records ? records->items.size() : 0;
}

const Value &List::record(size_t i) const
{
    return root.find("records")->items.at(i);
}

Value &List::record(size_t i)
{
    return root.find("records")->items.at(i);
}

std::string List::application_id(size_t i) const
{
    const Value *v = record(i).find("application_id");
    return v ? v->text() : std::string();
}

std::string List::function_id(size_t i) const
{
    const Value *v = record(i).find("function_id");
    return v ? v->text() : std::string();
}

std::string List::type(size_t i) const
{
    const Value *v = record(i).find("type");
    return v ? v->text() : std::string();
}

Required List::required(size_t i) const
{
    std::string t = type(i);
    return t == "ApplicationUpdateRequired" ? Required::Application
         : t == "SystemUpdateRequired" ? Required::System
         : t == "Prohibited" ? Required::None
         : Required::Other;
}

bool List::application_version(size_t i, uint32_t *version) const
{
    const Value *application = record(i).find("application");
    return application && read_number(application->find("version"), version);
}

bool List::system_version(size_t i, uint32_t version[3]) const
{
    const Value *system = record(i).find("system");
    if (!system) {
        return false;
    }
    for (int k = 0; k < 3; k++) {
        if (!read_number(system->find(kSystemParts[k]), &version[k])) {
            return false;
        }
    }
    return true;
}

void List::set_application_version(size_t i, uint32_t version)
{
    Value &application = record(i).member("application");
    application.type = Value::Object;
    application.member("version") = number_value(version);
}

void List::set_system_version(size_t i, const uint32_t version[3])
{
    Value &system = record(i).member("system");
    system.type = Value::Object;
    for (int k = 0; k < 3; k++) {
        system.member(kSystemParts[k]) = number_value(version[k]);
    }
}

void List::remove(size_t i)
{
    std::vector<Value> &records = root.find("records")->items;
    records.erase(records.begin() + i);
}

bool List::add(const std::string &id, Required required,
               const uint32_t version[3], std::string *error)
{
    std::string hex = id;
    if (hex.compare(0, 2, "0x") == 0 || hex.compare(0, 2, "0X") == 0) {
        hex.erase(0, 2);
    }
    if (hex.size() != 16 ||
        hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
        return fail(error, "The id must be 16 hex digits");
    }
    for (char &c : hex) {
        if (c >= 'A' && c <= 'F') {
            c += 'a' - 'A';
        }
    }
    if (required == Required::Other) {
        return fail(error, "Unknown record type");
    }
    std::string full = "0x" + hex;
    for (size_t i = 0; i < size(); i++) {
        std::string other = application_id(i);
        for (char &c : other) {
            if (c >= 'A' && c <= 'F') {
                c += 'a' - 'A';
            }
        }
        if (other == full && function_id(i) == "Launch") {
            return fail(error, full + " is already in the list");
        }
    }

    Value r;
    r.type = Value::Object;
    r.member("application_id") = string_value(full);
    r.member("function_id") = string_value("Launch");
    r.member("type") = string_value(
        required == Required::Application ? "ApplicationUpdateRequired"
        : required == Required::System ? "SystemUpdateRequired" : "Prohibited");
    root.find("records")->items.push_back(std::move(r));
    if (required == Required::Application) {
        set_application_version(size() - 1, version[0]);
    } else if (required == Required::System) {
        set_system_version(size() - 1, version);
    }
    return true;
}

bool find_file(const std::string &image, size_t *offset, size_t *size,
               std::string *error)
{
    /*
     * The header is ten 64-bit values: its size, then offset and size of the
     * directory hash, directory, file hash and file tables, and the data's
     * offset. A file entry holds its data's offset and size at 8 and 16.
     */
    const char *bad = "Not a RomFS image with one file";
    if (image.size() < 0x50 || le(image, 0, 8) != 0x50) {
        return fail(error, bad);
    }
    uint64_t table = le(image, 56, 8), table_size = le(image, 64, 8);
    uint64_t data = le(image, 72, 8);
    if (table > image.size() || table_size > image.size() - table ||
        table_size < 32 || data > image.size()) {
        return fail(error, bad);
    }
    uint64_t name = le(image, table + 28, 4);
    if (name > table_size || 32 + ((name + 3) & ~3ull) != table_size) {
        return fail(error, bad);
    }
    uint64_t at = le(image, table + 8, 8), length = le(image, table + 16, 8);
    if (at > image.size() - data || length > image.size() - data - at) {
        return fail(error, bad);
    }
    *offset = data + at;
    *size = length;
    return true;
}

static bool load_text(const std::string &path, std::string *text, std::string *error)
{
    std::string image;
    size_t offset, size;
    if (!read_all(path, &image, error) || !find_file(image, &offset, &size, error)) {
        return false;
    }
    *text = image.substr(offset, size);
    return true;
}

bool load(const std::string &path, List *list, std::string *error)
{
    std::string text;
    return load_text(path, &text, error) && list->parse(text, error);
}

bool save(const std::string &original_path, const std::string &override_path,
          const List &list, std::string *error)
{
    return write_json(original_path, override_path, list.serialize(), error);
}

bool restore(const std::string &original_path, const std::string &override_path,
             std::string *error)
{
    std::string text, image;
    size_t offset, size;
    if (!load_text(original_path, &text, error) ||
        !create_override(original_path, override_path, error) ||
        !read_all(override_path, &image, error) ||
        !find_file(image, &offset, &size, error)) {
        return false;
    }
    /* Byte for byte where it fits, else without its trailing white space. */
    if (text.size() > size) {
        text.erase(text.find_last_not_of(" \t\r\n") + 1);
    }
    return write_json(original_path, override_path, text, error);
}

} // namespace blacklist
