/*
 * The save data in a Switch 2 NAND image: listing users and their saves, and
 * moving a save to or from a folder on the PC.
 *
 * Plain C++, so that ounce/tools/test_save_manager.cpp builds without QEMU.
 * All strings and paths are UTF-8.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SAVE_MANAGER_H
#define UI_SAVE_MANAGER_H

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace saves {

/* A user id as the save data's attribute holds it. */
using Uid = std::array<uint8_t, 16>;

struct User {
    Uid id{};
    std::string nickname;
};

struct SaveEntry {
    uint64_t title = 0;
    uint64_t save_id = 0;
    uint64_t size = 0; /* of the files, as last committed */
    int64_t time = 0;  /* from the extra data; 0 when not recorded */
};

/* Where a title's name came from. */
enum class NameSource { Id, BuiltIn, ControlCache, NamesFile };

struct Title {
    uint64_t id = 0;
    std::string name;
    NameSource source = NameSource::Id;
};

using Names = std::map<uint64_t, std::string>;

/* "title id = name" lines; '#' starts a comment. */
Names load_names(const std::string &path);

std::string title_hex(uint64_t title);
/* The folder for a title's export: "name [title id]", safe on Windows. */
std::string folder_name(const std::string &name, uint64_t title);
std::string safe_name(const std::string &name);

/* Whether @path is a NAND image the manager understands. */
bool is_nand_image(const std::string &path);

/*
 * One NAND image, opened. Only one can be open at a time in a process; a
 * second open waits. A writable open fails if anything else, such as a
 * running guest, has the image open for writing.
 */
class Image {
public:
    Image() = default;
    Image(const Image &) = delete;
    Image &operator=(const Image &) = delete;
    ~Image();

    bool open(const std::string &path, bool writable, std::string *error);
    void close();

    bool users(std::vector<User> *out, std::string *error);
    /* The user's account saves. */
    bool list(const Uid &user, std::vector<SaveEntry> *out, std::string *error);
    /* Every title known here: from the saves, ns's cache and @names. */
    std::vector<Title> titles(const Names &names);
    Title title(uint64_t id, const Names &names);

    /*
     * Copies the committed save into @dir. An existing @dir is kept under
     * another name.
     */
    bool export_save(const Uid &user, uint64_t title, const std::string &name,
                     const std::string &dir, std::string *error);

    /*
     * Makes the files of @dir the user's save of @title. A save there is first
     * exported below @backup_dir; @backup, if given, receives that folder. On
     * failure the old save stays.
     */
    bool import_save(const Uid &user, uint64_t title, const std::string &name,
                     const std::string &dir, const std::string &backup_dir,
                     std::string *error, std::string *backup = nullptr);

private:
    bool is_open = false;
};

/* Whether @dir can be imported as a save of @title. */
bool check_source(const std::string &dir, uint64_t title, std::string *error);

/*
 * Imports waiting for the next cold start, kept in "<image>.pending/". A new
 * request for the same user and title replaces the old one.
 */
struct Pending {
    std::string id;
    Uid user{};
    std::string nickname;
    uint64_t title = 0;
    std::string name;
    std::string error; /* why the last attempt failed */
};

bool stage(const std::string &image, const User &user, uint64_t title,
           const std::string &name, const std::string &dir, std::string *error);
std::vector<Pending> pending(const std::string &image);
bool cancel(const std::string &image, const std::string &id);

/*
 * Imports what is pending, and removes what succeeded. Only for when no guest
 * has the image open. Returns the number of failures; @log gets one line each.
 */
int apply_pending(const std::string &image, const std::string &backup_dir,
                  std::vector<std::string> *log);

/* For tests: every image write after the next @writes fails. -1 ends that. */
void fail_after_writes(long writes);
long write_count();

} // namespace saves

#endif
