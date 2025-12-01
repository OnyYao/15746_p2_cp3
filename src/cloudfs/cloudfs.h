#ifndef __CLOUDFS_H_
#define __CLOUDFS_H_

#include <string>
#include <dirent.h>
#include <map>
#include <set>
#include <vector>

#define MAX_PATH_LEN 4096
#define MAX_HOSTNAME_LEN 1024
#define MAX_NUM_SEGMENTS 1024

#define PROXY_PREFIX ".proxy_" // Prefix for proxy files
#define PROXY_PREFIX_LEN 7
#define TEMP_PREFIX ".temp_" // Prefix for temporary files
#define TEMP_PREFIX_LEN 6

#define CLOUD_BUCKET "cloudfs"

#define PROXY_FILE_MODE 0644 // Fixed permission of proxy files

// Metadata stored in the proxy file xattr.
#define XATTR_CLOUD_FLAG "user.cloudfs.iscloud"
#define XATTR_CLOUD_SIZE "user.cloudfs.size"        // File size (bytes)
#define XATTR_CLOUD_MTIME "user.cloudfs.mtime"      // Modification time (sec)
#define XATTR_CLOUD_MTIME_NS "user.cloudfs.mtimens" // Modification time (nsec)
#define XATTR_CLOUD_ATIME "user.cloudfs.atime"      // Access time (sec)
#define XATTR_CLOUD_ATIME_NS "user.cloudfs.atimens" // Access time (nsec)
#define XATTR_CLOUD_CTIME "user.cloudfs.ctime"      // Change time (sec)
#define XATTR_CLOUD_CTIME_NS "user.cloudfs.ctimens" // Change time (nsec)
#define XATTR_CLOUD_MODE "user.cloudfs.mode"        // File permissions
#define XATTR_CLOUD_UID "user.cloudfs.uid"          // User ID
#define XATTR_CLOUD_GID "user.cloudfs.gid"          // Group ID
#define XATTR_CLOUD_KEY "user.cloudfs.key"          // Cloud object key

#define XATTR_VALUE_MAX 256

struct FileSegment
{
  std::string md5_hash;
  off_t offset;
  size_t length;
};

// TODO: decide whether this struct is needed.
struct SegmentCache
{
  std::string md5_hash;
  char *data;
  size_t size;
  bool dirty;
  time_t last_access; // LRU ?
};

struct SegmentMetadata
{
  std::string md5_hash;
  std::string cloud_key;
  int ref_count;
  size_t size;

  std::string to_string() const
  {
    char buffer[512];
    snprintf(buffer, sizeof(buffer), "%s|%s|%d|%zu",
             md5_hash.c_str(),
             cloud_key.c_str(),
             ref_count,
             size);
    return std::string(buffer);
  }

  static SegmentMetadata from_string(const std::string &line) {
    SegmentMetadata meta;
    char md5[65], cloud_key[256];
    int ref_count;
    size_t size;
    
    if (sscanf(line.c_str(), "%64[^|]|%255[^|]|%d|%zu",
              md5, cloud_key, &ref_count, &size) == 4) {
        meta.md5_hash = md5;
        meta.cloud_key = cloud_key;
        meta.ref_count = ref_count;
        meta.size = size;
    }
    
    return meta;
}
};

typedef enum
{
  SSD = 0,
  CLOUD = 1,
  TEMP = 2
} file_location_t;

struct cloudfs_file_handle_t
{
  int fd;
  std::string fuse_path;    // Path in FUSE directory.
  std::string ssd_path;     // Path in virtual SSD.
  file_location_t location; // Location type.
  bool is_dirty;
  off_t original_size;

  // Fields for the segment.
  bool is_deduped;
  std::vector<FileSegment> segments;
  // std::set<std::string> downloaded_segment_md5s;        
  // off_t modified_start;
  // off_t modified_end;
  // size_t current_size;

  cloudfs_file_handle_t() :
    fd(-1), location(SSD), is_dirty(false),
    original_size(0), is_deduped(false) {}
};

typedef struct cloudfs_file_handle_t cloudfs_file_handle_t;

typedef struct
{
  DIR *dp; // Directory pointer
  std::string ssd_path;
} cloudfs_dir_handle_t;

#define LOG_FILE_PATH "/tmp/cloudfs.log"
extern FILE *log_file;

struct cloudfs_state
{
  char ssd_path[MAX_PATH_LEN];
  char fuse_path[MAX_PATH_LEN];
  char hostname[MAX_HOSTNAME_LEN];
  int ssd_size;
  int threshold;
  int avg_seg_size;
  int min_seg_size;
  int max_seg_size;
  int cache_size;
  int rabin_window_size;
  char no_dedup;
};

int cloudfs_start(struct cloudfs_state *state,
                  const char *fuse_runtime_name);
#endif
