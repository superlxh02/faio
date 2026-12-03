module;

#include <faio/fs/directory.hpp>
#include <faio/fs/file.hpp>
#include <faio/fs/path.hpp>

export module faio.fs;
export import faio.io;

export namespace faio::fs {
using ::faio::fs::DirBuilder;
using ::faio::fs::DirEntry;
using ::faio::fs::File;
using ::faio::fs::FileMetadata;
using ::faio::fs::OpenOptions;
using ::faio::fs::Permissions;
using ::faio::fs::DirectoryReader;
using ::faio::fs::canonicalize;
using ::faio::fs::copy;
using ::faio::fs::create_dir;
using ::faio::fs::create_dir_all;
using ::faio::fs::hard_link;
using ::faio::fs::metadata;
using ::faio::fs::Path;
using ::faio::fs::read;
using ::faio::fs::read_dir;
using ::faio::fs::read_to_string;
using ::faio::fs::recursive_remove_options_t;
using ::faio::fs::remove_dir;
using ::faio::fs::remove_dir_all;
using ::faio::fs::remove_file;
using ::faio::fs::rename;
using ::faio::fs::SeekFrom;
using ::faio::fs::set_permissions;
using ::faio::fs::symlink;
using ::faio::fs::symlink_metadata;
using ::faio::fs::write;
}  // namespace faio::fs
