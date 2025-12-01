#include <cassert>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <getopt.h>
#include <limits.h>
#include <openssl/md5.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include "cloudapi.h"
#include "dedup.h"
#include "cloudfs.h"

#define UNUSED __attribute__((unused))

#define BLOCK_BYTES 512

static struct cloudfs_state state_;
static FILE *upload_fp = NULL;   // Callback function used by cloud upload API.
static FILE *download_fp = NULL; // Callback function used by cloud download API.
FILE *log_file = NULL;           // File for logging.

static std::unordered_map<std::string, SegmentMetadata> segment_table;
static std::string segment_table_path;
static bool segment_table_dirty = false;
static rabinpoly_t *global_rabin = nullptr;
// static char temp_seg_path[] = "/tmp/cloudfs_temp_seg";

static int cloudfs_error(const char *error_str)
{
  int retval = -errno;

  // TODO:
  //
  // You may want to add your own logging/debugging functions for printing
  // error messages. For example:
  //
  // debug_msg("ERROR happened. %s\n", error_str, strerror(errno));
  //

  // fprintf(stderr, "CloudFS Error: %s\n", error_str);

  fprintf(stderr, "CloudFS Error: %s (errno=%d: %s)\n", error_str, errno, strerror(errno));

  /* FUSE always returns -errno to caller (yes, it is negative errno!) */
  if (log_file)
  {
    fprintf(log_file, "[ERROR][%s:%d] %s (errno=%d: %s)\n",
            __func__, __LINE__, error_str, errno, strerror(errno));
    fflush(log_file);
  }
  return retval;
}

/**
 * A helper function to print out information messages.
 */
static int cloudfs_info(const char *fmt, ...)
{
  // Create a va_list to hold the arguments.
  va_list args, args_copy;
  va_start(args, fmt);
  va_copy(args_copy, args);

  fprintf(stdout, "CloudFS Info: ");
  vfprintf(stdout, fmt, args);
  fprintf(stdout, "\n");

  if (log_file)
  {
    fprintf(log_file, "CloudFS Info: ");
    vfprintf(log_file, fmt, args_copy);
    fprintf(log_file, "\n");
    fflush(log_file);
  }

  // Free the va_list.
  va_end(args_copy);
  va_end(args);
  return 0;
}

/**
 * Computes the MD5 hash of a given block of data.
 */
std::string compute_md5(const void *data, size_t size)
{
  unsigned char md5_digest[MD5_DIGEST_LENGTH];
  MD5((unsigned char *)data, size, md5_digest);

  char md5_string[33];
  for (int i = 0; i < MD5_DIGEST_LENGTH; i++)
  {
    sprintf(&md5_string[i * 2], "%02x", (unsigned int)md5_digest[i]);
  }
  md5_string[32] = '\0';

  return std::string(md5_string);
}

/**
 * Compute the MD5 hash of a segment in a file.
 */
std::string compute_segment_md5(int fd, off_t offset, size_t length)
{
  char *buffer = (char *)malloc(length);
  if (!buffer)
    return "";

  pread(fd, buffer, length, offset);
  std::string md5 = compute_md5(buffer, length);

  free(buffer);
  return md5;
}

// This part is used to manage the segement table.

/**
 * Loads the segment table from the SSD. The segment table is stored in a file
 * named by the segment_table_path variable. Each line of the file represents
 * a single segment and its associated metadata. The format of the line is:
 * <md5_hash> <cloud_key> <ref_count> <size>.
 */
int load_segment_table()
{
  segment_table.clear();

  FILE *fp = fopen(segment_table_path.c_str(), "r");
  if (!fp)
  {
    cloudfs_info("Segment table not found, creating new one");
    return 0;
  }

  char line[512];

  while (fgets(line, sizeof(line), fp))
  {
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\n')
    {
      line[len - 1] = '\0';
    }

    SegmentMetadata meta = SegmentMetadata::from_string(line);

    // Update the segment table.
    if (!meta.md5_hash.empty())
    {
      segment_table[meta.md5_hash] = meta;
    }
  }

  fclose(fp);
  segment_table_dirty = false;

  return 0;
}

/**
 * Saves the segment table to the SSD. The segment table is stored in a file
 * named by the segment_table_path variable. Each line of the file represents
 * a single segment and its associated metadata. The format of the line is:
 * <md5_hash> <cloud_key> <ref_count> <size>.
 */
int save_segment_table()
{
  if (!segment_table_dirty)
  {
    return 0;
  }

  FILE *fp = fopen(segment_table_path.c_str(), "w");
  if (!fp)
  {
    cloudfs_error("Failed to open segment table for writing");
    return -errno;
  }

  for (const auto &pair : segment_table)
  {
    fprintf(fp, "%s\n", pair.second.to_string().c_str());
  }

  fclose(fp);
  segment_table_dirty = false;

  return 0;
}

/**
 * Checks whether a segment with a given MD5 hash exists in the segment table.
 */
bool segment_exists(const std::string &md5)
{
  return segment_table.find(md5) != segment_table.end();
}

/**
 * Returns the cloud key associated with a given segment MD5 hash. If the
 * segment does not exist in the segment table, it will return a default cloud
 * key of the form "seg_<md5>".
 */
std::string get_segment_cloud_key(const std::string &md5)
{
  if (segment_exists(md5))
  {
    return segment_table[md5].cloud_key;
  }

  return "seg_" + md5;
}

/**
 * Adds a reference to a segment with the given MD5 hash. If the segment does not
 * exist in the segment table, it will create a new entry with a reference count
 * of 1. If the segment already exists, it will increment the reference count.
 */
int add_segment_reference(const std::string &md5, size_t size)
{
  if (segment_exists(md5))
  {
    segment_table[md5].ref_count++;
  }
  else
  {
    SegmentMetadata meta;
    meta.md5_hash = md5;
    meta.cloud_key = "seg_" + md5;
    meta.ref_count = 1;
    meta.size = size;

    segment_table[md5] = meta;
  }

  segment_table_dirty = true;
  return 0;
}

/**
 * Returns the reference count of a segment with the given MD5 hash. If the
 * segment does not exist in the segment table, it will return 0.
 */
int get_segment_refcount(const std::string &md5)
{
  if (segment_exists(md5))
  {
    return segment_table[md5].ref_count;
  }

  return 0;
}

/**
 * Removes a reference to a segment with the given MD5 hash. If the reference count
 * of the segment reaches 0, it will set the should_delete_from_cloud parameter to
 * true and remove the segment from the segment table. If the segment does not
 * need to be deleted from the cloud, it will simply decrement the reference
 * count.
 */
int remove_segment_reference(const std::string &md5, bool &should_delete_from_cloud)
{
  should_delete_from_cloud = false;

  if (!segment_exists(md5))
  {
    cloudfs_error("Trying to remove reference to non-existent segment");
    return -1;
  }

  segment_table[md5].ref_count--;

  if (get_segment_refcount(md5) == 0)
  {
    // Mark the segment for deletion from the cloud.
    should_delete_from_cloud = true;
    std::string cloud_key = segment_table[md5].cloud_key;

    segment_table.erase(md5);
  }

  segment_table_dirty = true;
  return 0;
}

/**
 * Clears the segment table. This function is used to reset the segment table
 * to its initial state.
 */
void clear_segment_table()
{
  segment_table.clear();
  segment_table_dirty = true;
}

// This part is used to split the segments with the Rabin api.

/**
 * Segments a file into a vector of FileSegments using the Rabin fingerprint API.
 * The function will read the file in chunks of 64KB and pass it through the
 * Rabin fingerprint API. The API will find the boundaries between segments and
 * return the number of bytes processed. The function will then create a
 * FileSegment object and add it to the vector.
 */
int segment_file_with_rabin(const char *file_path,
                            std::vector<FileSegment> &segments)
{
  segments.clear();

  struct stat stbuf;
  if (stat(file_path, &stbuf) != 0)
  {
    cloudfs_error("Failed to stat file");
    return -errno;
  }
  off_t file_size = stbuf.st_size;

  if (!global_rabin)
  {
    cloudfs_error("Rabin not initialized");
    return -1;
  }

  rabin_reset(global_rabin);

  FILE *fp = fopen(file_path, "rb");
  if (!fp)
  {
    cloudfs_error("Failed to open file for segmentation.");
    return -errno;
  }

  char buffer[64 * 1024];
  std::vector<char> current_segment;
  off_t segment_start = 0;
  int segment_count = 0;

  while (true)
  {
    // Read data from the file.
    size_t bytes_read = fread(buffer, 1, sizeof(buffer), fp);
    if (bytes_read == 0)
    {
      break;
    }

    size_t buffer_pos = 0;

    while (buffer_pos < bytes_read)
    {
      int is_boundary = 0;
      int consumed = rabin_segment_next(global_rabin,
                                        buffer + buffer_pos,
                                        bytes_read - buffer_pos,
                                        &is_boundary);

      if (consumed < 0)
      {
        fclose(fp);
        cloudfs_error("Rabin segmentation failed");
        return -1;
      }
      else if (consumed == 0)
      {
        fclose(fp);
        cloudfs_info("0 Bytes processed by the Rabin in file %s", file_path);
        break;
      }

      current_segment.insert(current_segment.end(),
                             buffer + buffer_pos,
                             buffer + buffer_pos + consumed);

      if (is_boundary)
      {
        // Create a segment.
        FileSegment seg;
        seg.offset = segment_start;
        seg.length = current_segment.size();
        seg.md5_hash = compute_md5(current_segment.data(),
                                   current_segment.size());

        segments.push_back(seg);
        segment_count++;

        segment_start += current_segment.size();
        current_segment.clear();
      }

      buffer_pos += consumed;
    }
  }

  // Add the last segment.
  if (!current_segment.empty())
  {
    FileSegment seg;
    seg.offset = segment_start;
    seg.length = current_segment.size();
    seg.md5_hash = compute_md5(current_segment.data(),
                               current_segment.size());

    segments.push_back(seg);
    segment_count++;
  }

  off_t total_covered = 0;
  for (const auto &seg : segments)
  {
    total_covered += seg.length;
  }

  // Check if segmentation covered the entire file.
  if (total_covered != file_size)
  {
    cloudfs_error("CRITICAL: Segmentation incomplete in File!");
    return -1;
  }

  for (int i = 0; i < segments.size(); i++)
  {
    if (i + 1 < segments.size())
      assert(segments[i + 1].offset == segments[i].offset + segments[i].length);
  }

  fclose(fp);
  return 0;
}

/**
 * Segments data using the Rabin fingerprint algorithm. The logic
 * is closed to the original segment_file_with_rabin function.
 */
int segment_data_with_rabin(const char *data, size_t size, off_t base_offset,
                            std::vector<FileSegment> &segments)
{
  segments.clear();

  if (!global_rabin)
  {
    cloudfs_error("Rabin not initialized");
    return -1;
  }

  rabin_reset(global_rabin);

  std::vector<char> current_segment;
  size_t data_pos = 0;
  off_t segment_start = base_offset;
  int segment_count = 0;

  while (data_pos < size)
  {
    int is_boundary = 0;
    int consumed = rabin_segment_next(global_rabin,
                                      data + data_pos,
                                      size - data_pos,
                                      &is_boundary);

    if (consumed < 0)
    {
      cloudfs_error("Rabin segmentation failed");
      return -1;
    }
    else if (consumed == 0)
    {
      cloudfs_info("0 Bytes processed by the Rabin in data");
      break;
    }

    current_segment.insert(current_segment.end(),
                           data + data_pos,
                           data + data_pos + consumed);

    if (is_boundary)
    {
      FileSegment seg;
      seg.offset = segment_start;
      seg.length = current_segment.size();
      seg.md5_hash = compute_md5(current_segment.data(),
                                 current_segment.size());

      segments.push_back(seg);
      segment_count++;

      segment_start += current_segment.size();
      current_segment.clear();
    }

    data_pos += consumed;
  }

  // Add the last segment.
  if (!current_segment.empty())
  {
    FileSegment seg;
    seg.offset = segment_start;
    seg.length = current_segment.size();
    seg.md5_hash = compute_md5(current_segment.data(),
                               current_segment.size());

    segments.push_back(seg);
    segment_count++;
  }

  off_t total_covered = 0;
  for (const auto &seg : segments)
  {
    total_covered += seg.length;
  }

  // Check if segmentation covered the entire file.
  if ((size_t)total_covered != size)
  {
    cloudfs_error("CRITICAL: Data segmentation incomplete in data!");
    return -1;
  }

  for (int i = 0; i < segments.size(); i++)
  {
    if (i + 1 < segments.size())
      assert(segments[i + 1].offset == segments[i].offset + segments[i].length);
  }

  return 0;
}

/**
 * Saves the given segments to the given proxy file. The proxy file is opened
 * in write mode and the segments are written to it in the format "md5_hash
 * offset length\n".
 */
int save_segments_to_proxy(const char *proxy_path,
                           const std::vector<FileSegment> &segments)
{
  // Save the previous mode.
  struct stat st;
  mode_t old_mode = 0;
  if (stat(proxy_path, &st) == 0)
  {
    old_mode = st.st_mode;
    if (!(old_mode & S_IWUSR))
    {
      // If the file is not writable, make it writable.
      chmod(proxy_path, old_mode | S_IWUSR);
    }
  }

  FILE *fp = fopen(proxy_path, "w");
  if (!fp)
  {
    cloudfs_error("Failed to open proxy file for writing segments.");
    return -errno;
  }

  for (const auto &seg : segments)
  {
    fprintf(fp, "%s %ld %zu\n",
            seg.md5_hash.c_str(),
            seg.offset,
            seg.length);
  }

  fclose(fp);

  // Restore the previous mode.
  if (old_mode != 0)
  {
    chmod(proxy_path, old_mode);
  }

  return 0;
}

/**
 * Loads the segments from the given proxy file into the given vector.
 * The proxy file is opened in read mode and the segments are read from it
 * in the format "md5_hash offset length\n".
 */
int load_segments_from_proxy(const char *proxy_path,
                             std::vector<FileSegment> &segments)
{
  segments.clear();

  FILE *fp = fopen(proxy_path, "r");
  if (!fp)
  {
    cloudfs_error("Failed to open proxy file for reading segments.");
    return -errno;
  }

  char md5_hash[65];
  off_t offset;
  size_t length;

  while (fscanf(fp, "%64s %ld %zu\n", md5_hash, &offset, &length) == 3)
  {
    FileSegment seg;
    seg.md5_hash = md5_hash;
    seg.offset = offset;
    seg.length = length;

    segments.push_back(seg);
  }

  fclose(fp);
  return 0;
}

/**
 * This function returns the SSD path for the given fuse path.
 * If the fuse path is empty or just "/", it returns the SSD path.
 * If the fuse path starts with "/", it strips the "/" and appends the
 * remaining path to the SSD path. Otherwise, it appends the fuse
 * path to the SSD path.
 */
std::string get_ssd_path(std::string &fuse_path)
{
  std::string result = state_.ssd_path;
  if (!result.empty() && result.back() != '/')
    result.push_back('/');

  if (fuse_path.empty() || fuse_path == "/")
    return result;
  if (!fuse_path.empty() && fuse_path.front() == '/')
    return result + fuse_path.substr(1);
  else
    return result + fuse_path;
}

/**
 * This function returns the proxy path for the given SSD path.
 * If the SSD path starts with "/", it strips the "/" and appends the
 * remaining path and the proxy prefix to the proxy path.
 */
std::string get_proxy_path(const std::string &ssd_path)
{
  size_t pos = ssd_path.find_last_of('/');
  if (pos != std::string::npos)
  {
    return ssd_path.substr(0, pos + 1) + PROXY_PREFIX +
           ssd_path.substr(pos + 1);
  }
  return std::string(PROXY_PREFIX) + ssd_path;
}

/**
 * This function returns the temporary path for the given SSD path.
 * If the SSD path starts with "/", it strips the "/" and appends the
 * remaining path and the temporary prefix to the temporary path.
 */
std::string get_temp_path(std::string &ssd_path)
{
  size_t pos = ssd_path.find_last_of('/');
  if (pos != std::string::npos)
  {
    return ssd_path.substr(0, pos + 1) + TEMP_PREFIX +
           ssd_path.substr(pos + 1);
  }
  return std::string(TEMP_PREFIX) + ssd_path;
}

/**
 * This function generates a cloud key for the given fuse path.
 * If the fuse path starts with "/", it strips the "/" and uses the
 * remaining path as the cloud key. Otherwise, it uses the fuse
 * path as the cloud key. The cloud key is generated by replacing
 * all "/" characters with "+" characters.
 */
std::string get_cloud_key(std::string &fuse_path)
{
  std::string key = (fuse_path[0] == '/') ? fuse_path.substr(1) : fuse_path;
  for (char &c : key)
  {
    if (c == '/')
      c = '+';
  }
  return key;
}

/**
 * This function checks if the given file name is a proxy file by
 * comparing the last part of the file name with the proxy prefix.
 */
bool is_proxy_file(std::string &file_name)
{
  size_t pos = file_name.find_last_of('/');
  size_t start = (pos != std::string::npos) ? pos + 1 : 0;

  return file_name.compare(start, PROXY_PREFIX_LEN,
                           PROXY_PREFIX) == 0;
}

/**
 * This function checks if the given file name is a temporary file by
 * comparing the last part of the file name with the temporary prefix.
 */
bool is_temp_file(std::string &file_name)
{
  size_t pos = file_name.find_last_of('/');
  size_t start = (pos != std::string::npos) ? pos + 1 : 0;

  return file_name.compare(start, TEMP_PREFIX_LEN,
                           TEMP_PREFIX) == 0;
}

/**
 * This function checks if the given file on the SSD is a cloud file
 * by checking the presence of a cloud flag xattr on the file.
 */
bool is_cloud_file(const char *ssd_path)
{
  char value[16];
  ssize_t size = getxattr(ssd_path, XATTR_CLOUD_FLAG, value, sizeof(value));
  if (size <= 0)
    return false;
  return value[0] == '1';
}

/**
 * This function checks if the given file name should be hidden by
 * checking if the file name is a proxy file or a temporary file.
 */
bool should_hide_file(std::string &file_name)
{
  return is_proxy_file(file_name) || is_temp_file(file_name);
}

/**
 * This function saves the metadata of a file to its proxy file.
 * The metadata includes the file size, modification time, access time,
 * change time, permissions, UID, and GID. The cloud object key is
 * also saved to the proxy file.
 *
 */
int save_metadata_to_proxy(const char *proxy_path, const struct stat *stbuf, const char *cloud_key)
{
  char value[XATTR_VALUE_MAX];

  // Check if proxy file is writable, if not, set write permission.
  struct stat proxy_stat;
  if (stat(proxy_path, &proxy_stat) == 0)
  {
    if (!(proxy_stat.st_mode & S_IWUSR))
    {
      chmod(proxy_path, proxy_stat.st_mode | S_IWUSR);
    }
  }

  // Set cloud flag.
  if (setxattr(proxy_path, XATTR_CLOUD_FLAG, "1", 2, 0) != 0)
  {
    cloudfs_error("Failed to set cloud flag");
    return -errno;
  }

  // Save size.
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_size);
  setxattr(proxy_path, XATTR_CLOUD_SIZE, value, strlen(value) + 1, 0);

  // Save modification time.
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_mtime);
  setxattr(proxy_path, XATTR_CLOUD_MTIME, value, strlen(value) + 1, 0);
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_mtim.tv_nsec);
  setxattr(proxy_path, XATTR_CLOUD_MTIME_NS, value, strlen(value) + 1, 0);

  // Save access time.
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_atime);
  setxattr(proxy_path, XATTR_CLOUD_ATIME, value, strlen(value) + 1, 0);
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_atim.tv_nsec);
  setxattr(proxy_path, XATTR_CLOUD_ATIME_NS, value, strlen(value) + 1, 0);

  // Save change time.
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_ctime);
  setxattr(proxy_path, XATTR_CLOUD_CTIME, value, strlen(value) + 1, 0);
  snprintf(value, sizeof(value), "%ld", (long)stbuf->st_ctim.tv_nsec);
  setxattr(proxy_path, XATTR_CLOUD_CTIME_NS, value, strlen(value) + 1, 0);

  // Save mode.
  snprintf(value, sizeof(value), "%o", stbuf->st_mode);
  setxattr(proxy_path, XATTR_CLOUD_MODE, value, strlen(value) + 1, 0);

  // Save UID and GID.
  snprintf(value, sizeof(value), "%d", stbuf->st_uid);
  setxattr(proxy_path, XATTR_CLOUD_UID, value, strlen(value) + 1, 0);
  snprintf(value, sizeof(value), "%d", stbuf->st_gid);
  setxattr(proxy_path, XATTR_CLOUD_GID, value, strlen(value) + 1, 0);

  // Save cloud key.
  setxattr(proxy_path, XATTR_CLOUD_KEY, cloud_key, strlen(cloud_key) + 1, 0);

  return 0;
}

/**
 * This function loads the metadata of a file from its proxy file.
 * The metadata includes the file size, modification time, access time,
 * change time, permissions, UID, and GID.
 */
int load_metadata_from_proxy(const char *proxy_path, struct stat *stbuf)
{
  char value[XATTR_VALUE_MAX];
  ssize_t size;

  // Load size.
  size = getxattr(proxy_path, XATTR_CLOUD_SIZE, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_size = atol(value);
  }

  // Load modification time.
  size = getxattr(proxy_path, XATTR_CLOUD_MTIME, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_mtime = atol(value);
  }
  size = getxattr(proxy_path, XATTR_CLOUD_MTIME_NS, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_mtim.tv_nsec = atol(value);
  }

  // Load access time.
  size = getxattr(proxy_path, XATTR_CLOUD_ATIME, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_atime = atol(value);
  }
  size = getxattr(proxy_path, XATTR_CLOUD_ATIME_NS, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_atim.tv_nsec = atol(value);
  }

  // Load change time.
  size = getxattr(proxy_path, XATTR_CLOUD_CTIME, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_ctime = atol(value);
  }
  size = getxattr(proxy_path, XATTR_CLOUD_CTIME_NS, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_ctim.tv_nsec = atol(value);
  }

  // Load mode.
  size = getxattr(proxy_path, XATTR_CLOUD_MODE, value, sizeof(value));
  if (size > 0)
  {
    unsigned int mode;
    sscanf(value, "%o", &mode);
    stbuf->st_mode = mode;
  }

  // Load UID and GID.
  size = getxattr(proxy_path, XATTR_CLOUD_UID, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_uid = atoi(value);
  }
  size = getxattr(proxy_path, XATTR_CLOUD_GID, value, sizeof(value));
  if (size > 0)
  {
    stbuf->st_gid = atoi(value);
  }

  return 0;
}

/**
 * This function checks if the current process has the given permissions
 * on the file described by stbuf.
 */
int check_permission(const struct stat *stbuf, int mode)
{
  uid_t uid = getuid();
  gid_t gid = getgid();

  // Check root.
  if (uid == 0)
  {
    return 0;
  }

  // Check owner permissions.
  if (uid == stbuf->st_uid)
  {
    if ((mode & R_OK) && !(stbuf->st_mode & S_IRUSR))
      return -EACCES;
    if ((mode & W_OK) && !(stbuf->st_mode & S_IWUSR))
      return -EACCES;
    if ((mode & X_OK) && !(stbuf->st_mode & S_IXUSR))
      return -EACCES;
    return 0;
  }

  // Check group permissions.
  if (gid == stbuf->st_gid)
  {
    if ((mode & R_OK) && !(stbuf->st_mode & S_IRGRP))
      return -EACCES;
    if ((mode & W_OK) && !(stbuf->st_mode & S_IWGRP))
      return -EACCES;
    if ((mode & X_OK) && !(stbuf->st_mode & S_IXGRP))
      return -EACCES;
    return 0;
  }

  // Check other permissions.
  if ((mode & R_OK) && !(stbuf->st_mode & S_IROTH))
    return -EACCES;
  if ((mode & W_OK) && !(stbuf->st_mode & S_IWOTH))
    return -EACCES;
  if ((mode & X_OK) && !(stbuf->st_mode & S_IXOTH))
    return -EACCES;

  return 0;
}

/**
 * This function reads from the file pointed to by upload_fp and returns
 * the number of bytes read. If upload_fp is NULL, it returns 0.
 */
static int upload_callback(char *buffer, int bufferLength)
{
  if (!upload_fp)
    return 0;
  size_t bytes_read = fread(buffer, 1, bufferLength, upload_fp);
  return bytes_read;
}

/**
 * This function writes to the file pointed to by download_fp and returns
 * the number of bytes written. If download_fp is NULL, it returns 0.
 */
static int download_callback(const char *buffer, int bufferLength)
{
  if (!download_fp)
    return 0;
  size_t bytes_written = fwrite(buffer, 1, bufferLength, download_fp);
  return bytes_written;
}

/**
 * This function uploads a file to the cloud using the cloud_put_object API.
 * It first opens the file to upload, then gets the file info using fstat.
 * It then sets the global context to point to the open file, calls the cloud API
 * to upload the file, and finally cleans up by closing the file and resetting the
 * global context.
 */
int upload_file_to_cloud(const char *local_path, const char *cloud_key)
{
  FILE *fp = fopen(local_path, "rb");
  if (!fp)
  {
    cloudfs_error("Failed to open file for upload");
    return -1;
  }

  // Get file info.
  struct stat stbuf;
  if (fstat(fileno(fp), &stbuf) != 0)
  {
    fclose(fp);
    cloudfs_error("Failed to stat file");
    return -1;
  }

  // Set global context.
  upload_fp = fp;

  // Call cloud API.
  S3Status status = cloud_put_object(CLOUD_BUCKET, cloud_key,
                                     stbuf.st_size, upload_callback);
  upload_fp = NULL;
  fclose(fp);

  if (status != S3StatusOK)
  {
    cloudfs_error("cloud_put_object failed");
    return -1;
  }
  return 0;
}

/**
 * This function downloads a file from the cloud using the cloud_get_object API.
 * It first creates the local file, then sets the global context to point to the open file,
 * calls the cloud API to download the file, and finally cleans up by closing the file
 * and resetting the global context.
 */
int download_file_from_cloud(const char *cloud_key, const char *local_path)
{
  // Create local file.
  FILE *fp = fopen(local_path, "wb");
  if (!fp)
  {
    cloudfs_error("Failed to create local file");
    return -1;
  }
  download_fp = fp;
  S3Status status = cloud_get_object(CLOUD_BUCKET, cloud_key,
                                     download_callback);
  download_fp = NULL;
  fclose(fp);
  if (status != S3StatusOK)
  {
    cloudfs_error("cloud_get_object failed");
    unlink(local_path); // Delete incomplete file
    return -1;
  }

  return 0;
}

/**
 * This function deletes a file from the cloud using the cloud_delete_object API.
 */
int delete_file_from_cloud(const char *cloud_key)
{
  S3Status status = cloud_delete_object(CLOUD_BUCKET, cloud_key);
  if (status != S3StatusOK)
  {
    cloudfs_error("cloud_delete_object failed");
    return -1;
  }

  return 0;
}

/**
 * This function migrates a file from the SSD to the cloud by uploading it and
 * replacing the original file with a proxy file. It also saves the file metadata
 * to the proxy file and finally clear the data of the previous file.
 */
int migrate_to_cloud(const char *ssd_path, const char *fuse_path)
{
  // Get file info.
  struct stat stbuf;
  if (stat(ssd_path, &stbuf) != 0)
  {
    cloudfs_error("Cannot stat file for migration");
    return -errno;
  }

  // Generate cloud key.
  std::string fuse_path_str(fuse_path);
  std::string cloud_key = get_cloud_key(fuse_path_str);

  // Upload to cloud.
  if (upload_file_to_cloud(ssd_path, cloud_key.c_str()) != 0)
  {
    cloudfs_error("Upload failed, aborting migration");
    return -1;
  }

  // Create proxy file.
  std::string ssd_path_str(ssd_path);
  std::string proxy_path = get_proxy_path(ssd_path_str);
  if (rename(ssd_path, proxy_path.c_str()) != 0)
  {
    cloudfs_error("Failed to rename to proxy");
    // Cleanup cloud file.
    delete_file_from_cloud(cloud_key.c_str());
    return -errno;
  }

  // Save metadata to proxy file.
  if (save_metadata_to_proxy(proxy_path.c_str(), &stbuf,
                             cloud_key.c_str()) != 0)
  {
    cloudfs_error("Failed to save metadata");
    return -1;
  }

  // Clear the data file.
  if (truncate(proxy_path.c_str(), 0) != 0)
  {
    cloudfs_error("Failed to truncate proxy file");
  }

  return 0;
}

// This part supports downloading/uploading segements from/to the cloud.

/**
 * This function takes a segment of data and its corresponding MD5 hash and
 * uploads it to the cloud. It also saves the MD5 hash of the segment
 * to the cloud so that it can be retrieved later.
 */
int upload_segment_to_cloud(const char *data, size_t size, const std::string &md5)
{
  std::string cloud_key = get_segment_cloud_key(md5);

  // Create temp file.
  char temp_seg_path[] = "/tmp/cloudfs_temp_segXXXXXX";

  int temp_fd = mkstemp(temp_seg_path);
  if (temp_fd < 0)
  {
    cloudfs_error("Failed to create temp file for segment upload");
    return -1;
  }

  ssize_t written = write(temp_fd, data, size);
  close(temp_fd);

  if (written != (ssize_t)size)
  {
    unlink(temp_seg_path);
    cloudfs_error("Failed to write segment to temp file");
    return -1;
  }

  int ret = upload_file_to_cloud(temp_seg_path, cloud_key.c_str());

  // Cleanup temp file.
  unlink(temp_seg_path);

  if (ret != 0)
  {
    cloudfs_error("Segment upload failed.");
  }

  return ret;
}

/**
 * The function downloads the segment to a temporary file,
 * reads the file and allocates memory to store the segment data, and
 * returns the segment data and its size through the out_data and out_size
 * parameters.
 */
int download_segment_from_cloud(const std::string &md5, char **out_data, size_t *out_size)
{
  std::string cloud_key = get_segment_cloud_key(md5);

  // Create temp file.
  char temp_seg_path[] = "/tmp/cloudfs_temp_segXXXXXX";
  int temp_fd = mkstemp(temp_seg_path);
  if (temp_fd < 0)
  {
    cloudfs_error("Failed to create temp file for segment download");
    return -1;
  }
  close(temp_fd);

  if (download_file_from_cloud(cloud_key.c_str(), temp_seg_path) != 0)
  {
    unlink(temp_seg_path);
    cloudfs_error("Failed to download segment.");
    return -1;
  }

  struct stat st;
  if (stat(temp_seg_path, &st) != 0)
  {
    unlink(temp_seg_path);
    cloudfs_error("Failed to stat temp file");
    return -1;
  }

  *out_size = st.st_size;
  *out_data = (char *)malloc(*out_size);
  if (!*out_data)
  {
    unlink(temp_seg_path);
    cloudfs_error("Failed to allocate memory for segment");
    return -1;
  }

  FILE *fp = fopen(temp_seg_path, "rb");
  if (!fp)
  {
    free(*out_data);
    unlink(temp_seg_path);
    cloudfs_error("Failed to open temp file for reading");
    return -1;
  }

  size_t bytes_read = fread(*out_data, 1, *out_size, fp);
  fclose(fp);
  unlink(temp_seg_path);

  if (bytes_read != *out_size)
  {
    free(*out_data);
    cloudfs_error("Failed to read segment data");
    return -1;
  }
  return 0;
}

/**
 * Downloads a segment from the cloud into the temporary file.
 * The function takes a file handle and a segment index as input.
 * It will download the segment from the cloud and write it to the
 * temporary file. If the segment size does not match, it will return
 * an error.
 */
int download_segment(cloudfs_file_handle_t *fh, int seg_idx)
{
  if (seg_idx < 0 || seg_idx >= (int)fh->segments.size())
  {
    cloudfs_error("Invalid segment index");
    return -EINVAL;
  }

  const FileSegment &seg = fh->segments[seg_idx];

  char *seg_data = nullptr;
  size_t seg_size = 0;

  if (download_segment_from_cloud(seg.md5_hash, &seg_data, &seg_size) != 0)
  {
    cloudfs_error("Failed to download segment from cloud");
    return -EIO;
  }

  // Judge the size.
  if (seg_size != seg.length)
  {
    cloudfs_error("Segment size mismatch.");
    free(seg_data);
    return -EIO;
  }

  // Write the segment to the file.
  ssize_t written = pwrite(fh->fd, seg_data, seg_size, seg.offset);
  free(seg_data);

  if (written != (ssize_t)seg_size)
  {
    cloudfs_error("Failed to write segment to temp file");
    return -EIO;
  }

  return 0;
}

int remove_segments_references(const std::vector<FileSegment> &segments)
{
  for (const auto &seg : segments)
  {
    bool should_delete = false;
    remove_segment_reference(seg.md5_hash, should_delete);

    if (should_delete)
    {
      std::string cloud_key = get_segment_cloud_key(seg.md5_hash);
      if (delete_file_from_cloud(cloud_key.c_str()) != 0)
      {
        cloudfs_error("Failed to delete segment from cloud");
      }
    }
  }
  return 0;
}

int upload_segment_from_fd(int fd, const FileSegment &seg)
{
  if (segment_exists(seg.md5_hash))
  {
    return 0;
  }

  char *seg_data = (char *)malloc(seg.length);
  if (!seg_data)
  {
    cloudfs_error("Failed to allocate memory for segment upload");
    return -ENOMEM;
  }

  ssize_t bytes_read = pread(fd, seg_data, seg.length, seg.offset);
  if (bytes_read != (ssize_t)seg.length)
  {
    free(seg_data);
    cloudfs_error("Failed to read segment data");
    return -EIO;
  }

  int ret = upload_segment_to_cloud(seg_data, seg.length, seg.md5_hash);
  free(seg_data);

  if (ret != 0)
  {
    cloudfs_error("Failed to upload segment to cloud");
    return -EIO;
  }

  return 0;
}

int batch_upload_segments_from_fd(int fd, const std::vector<FileSegment> &segments)
{
  for (const auto &seg : segments)
  {
    if (upload_segment_from_fd(fd, seg) != 0)
    {
      return -EIO;
    }
    add_segment_reference(seg.md5_hash, seg.length);
  }
  return 0;
}

/**
 * Migrates a file from the SSD to the cloud, with deduplication. The file is
 * divided into segments, and each segment is uploaded to the cloud. A proxy
 * file is created for the file, which contains the segment metadata and the
 * original file size. The original file on the SSD is renamed to the proxy
 * file.
 */
int migrate_to_cloud_with_dedup(const char *ssd_path, const char *fuse_path)
{
  struct stat stbuf;
  if (stat(ssd_path, &stbuf) != 0)
  {
    cloudfs_error("Cannot stat file for migration");
    return -errno;
  }

  // Divde the segments.
  std::vector<FileSegment> segments;
  if (segment_file_with_rabin(ssd_path, segments) != 0)
  {
    cloudfs_error("Failed to segment file");
    return -1;
  }

  if (segments.empty())
  {
    cloudfs_error("Segmentation produced NO segments!");
    return -1;
  }

  int fd = open(ssd_path, O_RDONLY);
  if (fd < 0)
  {
    cloudfs_error("Failed to open file for reading segment");
    return -errno;
  }
  batch_upload_segments_from_fd(fd, segments);
  close(fd);

  // Create proxy file.
  std::string ssd_path_str(ssd_path);
  std::string proxy_path = get_proxy_path(ssd_path_str);

  if (rename(ssd_path, proxy_path.c_str()) != 0)
  {
    cloudfs_error("Failed to rename to proxy");
    // Clear this file's segments.
    remove_segments_references(segments);
    return -errno;
  }

  // Save the segments in the proxy file.
  if (save_segments_to_proxy(proxy_path.c_str(), segments) != 0)
  {
    cloudfs_error("Failed to save segments to proxy");
    return -1;
  }

  // Save the metadata to proxy file.
  if (save_metadata_to_proxy(proxy_path.c_str(), &stbuf, "") != 0)
  {
    cloudfs_error("Failed to save metadata");
    return -1;
  }

  return 0;
}

/**
 * Finds the first and last segment in the file that overlaps with the given
 * range. If no segments overlap with the range, *first_idx and *last_idx
 * will be set to -1.
 */
void find_affected_segment_range(cloudfs_file_handle_t *fh,
                                 off_t range_start, off_t range_end,
                                 int *first_idx, int *last_idx)
{
  *first_idx = -1;
  *last_idx = -1;

  for (size_t i = 0; i < fh->segments.size(); i++)
  {
    off_t seg_start = fh->segments[i].offset;
    off_t seg_end = seg_start + fh->segments[i].length;

    if (seg_end > range_start && seg_start < range_end)
    {
      if (*first_idx == -1)
      {
        *first_idx = i;
      }
      *last_idx = i;
    }
  }
}

/**
 * Reads data from a temporary file and stores it in *out_data.
 * The function takes an open file descriptor, an offset, a size and
 * a pointer to a char* as input.
 */
int read_data_from_temp_file(int fd, off_t offset, size_t size, char **out_data)
{
  *out_data = (char *)malloc(size);
  if (!*out_data)
  {
    cloudfs_error("Failed to allocate memory");
    return -ENOMEM;
  }

  ssize_t bytes_read = pread(fd, *out_data, size, offset);
  if (bytes_read != (ssize_t)size)
  {
    cloudfs_error("Failed to read data from temp file.");
    free(*out_data);
    *out_data = nullptr;
    return -EIO;
  }

  return 0;
}

/**
 * Returns the actual size of the temporary file associated with the given file descriptor.
 * The actual size is the size of the file in blocks multiplied by the block size.
 */
off_t get_temp_file_actual_size(int fd)
{
  struct stat st;
  if (fstat(fd, &st) != 0)
  {
    cloudfs_error("Failed to stat temp file");
    return -1;
  }

  off_t actual_size = st.st_blocks * BLOCK_BYTES;

  return actual_size;
}

/**
 * Checks if the temporary file associated with the given file descriptor needs to be cleared.
 * The function calculates the estimated size of the temporary file and the size of the pending
 * segments which need to be downloaded. If the estimated size is greater than the threshold,
 * the function returns true, indicating that the temporary file should be cleared.
 */
bool should_clear_temp_file(cloudfs_file_handle_t *fh,
                            int start_idx, int end_idx)
{
  off_t current_size = get_temp_file_actual_size(fh->fd);
  if (current_size < 0)
  {
    cloudfs_error("Failed to get temp file size");
    return false;
  }

  // Calculate the size of the pending segments which need to be download.
  size_t size_to_download = 0;
  for (int i = start_idx; i <= end_idx; i++)
  {
    const FileSegment &seg = fh->segments[i];
    size_to_download += seg.length;
  }

  off_t estimated_size = current_size + size_to_download;

  if (estimated_size > state_.threshold)
  {
    return true;
  }

  return false;
}

/**
 * Clears the temporary file associated with the given file descriptor.
 * The function truncates the temporary file to 0, and then sets its logical size
 * to the original size of the file.
 */
int clear_entire_temp_file(cloudfs_file_handle_t *fh)
{
  if (fh->location != TEMP)
  {
    cloudfs_error("Not a temp file, cannot clear");
    return -EINVAL;
  }

  // Get the file's original size.
  off_t logical_size = fh->original_size;

  // Clear the temp file.
  if (ftruncate(fh->fd, 0) != 0)
  {
    cloudfs_error("Failed to truncate temp file to 0");
    return -errno;
  }

  // Set the logical size.
  if (ftruncate(fh->fd, logical_size) != 0)
  {
    cloudfs_error("Failed to restore temp file size");
    return -errno;
  }

  return 0;
}

/**
 * Converts a file from the SSD to a temporary file after dedup migration.
 * This function takes a file handle as input and converts the file from the SSD to a temporary file.
 * The function also loads the segments and metadata of the original file and stores them in the file handle.
 */
int convert_to_temp_after_dedup_migration(cloudfs_file_handle_t *fh)
{
  std::string fuse_path(fh->fuse_path);
  std::string original_ssd_path = get_ssd_path(fuse_path);
  std::string proxy_path = get_proxy_path(original_ssd_path);
  std::string temp_path = get_temp_path(original_ssd_path);

  // Load the segments and metadata from the proxy file.
  std::vector<FileSegment> segments;
  if (load_segments_from_proxy(proxy_path.c_str(), segments) != 0)
  {
    cloudfs_error("Failed to load segments from proxy");
    return -1;
  }

  struct stat proxy_stat;
  memset(&proxy_stat, 0, sizeof(proxy_stat));
  if (load_metadata_from_proxy(proxy_path.c_str(), &proxy_stat) != 0)
  {
    cloudfs_error("Failed to load metadata from proxy");
    return -1;
  }
  off_t file_size = proxy_stat.st_size;

  // Create the temp data file.
  int temp_fd = open(temp_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (temp_fd < 0)
  {
    cloudfs_error("Failed to create temp file");
    return -errno;
  }

  // Mark the logical size of the temp data file.
  if (ftruncate(temp_fd, file_size) != 0)
  {
    close(temp_fd);
    unlink(temp_path.c_str());
    cloudfs_error("Failed to set temp file size");
    return -errno;
  }

  fh->fd = temp_fd;
  fh->location = TEMP;
  fh->ssd_path = temp_path;
  fh->is_deduped = true;
  fh->segments = segments;
  fh->original_size = file_size;

  return 0;
}

/**
 * Converts a file from the SSD to a temporary file after no dedup migration.
 * This function takes a file handle as input and converts the file from the SSD to a temporary file.
 * The function first downloads the file from the cloud to the temporary file, and then
 * opens the temporary file and loads the metadata of the original file
 * and stores them in the file handle.
 */
int convert_to_temp_after_no_dedup_migration(cloudfs_file_handle_t *fh)
{
  std::string fuse_path(fh->fuse_path);
  std::string original_ssd_path = get_ssd_path(fuse_path);
  std::string proxy_path = get_proxy_path(original_ssd_path);
  std::string temp_path = get_temp_path(original_ssd_path);

  char cloud_key[PATH_MAX];
  ssize_t key_size = getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY,
                              cloud_key, sizeof(cloud_key));
  if (key_size <= 0)
  {
    cloudfs_error("Failed to get cloud key from proxy");
    return -EIO;
  }

  // Download the file from the cloud.
  if (download_file_from_cloud(cloud_key, temp_path.c_str()) != 0)
  {
    cloudfs_error("Failed to download file to temp");
    return -EIO;
  }

  int temp_fd = open(temp_path.c_str(), O_RDWR);
  if (temp_fd < 0)
  {
    unlink(temp_path.c_str());
    cloudfs_error("Failed to open temp file");
    return -errno;
  }

  struct stat proxy_stat;
  memset(&proxy_stat, 0, sizeof(proxy_stat));
  load_metadata_from_proxy(proxy_path.c_str(), &proxy_stat);

  fh->fd = temp_fd;
  fh->location = TEMP;
  fh->ssd_path = temp_path;
  fh->is_deduped = false;
  fh->original_size = proxy_stat.st_size;

  return 0;
}

/*
 * Initializes the FUSE file system (cloudfs) by checking if the mount points
 * are valid, and if all is well, it mounts the file system ready for usage.
 *
 */
void *cloudfs_init(struct fuse_conn_info *conn UNUSED)
{
  cloud_init(state_.hostname);

  // Create bucket.
  S3Status status = cloud_create_bucket(CLOUD_BUCKET);

  // Ignore error if bucket already exists.
  if (status != S3StatusOK && status != S3StatusErrorBucketAlreadyExists)
  {
    cloudfs_error("Failed to create bucket");
  }
  return NULL;
}

/**
 * Clean up the FUSE file system (cloudfs) by releasing the resources allocated
 * during the initialization process. This function is called when the FUSE
 * file system is unmounted. Also saves the segment table to disk and frees
 * the global rabin pointer.
 */
void cloudfs_destroy(void *data UNUSED)
{
  if (!state_.no_dedup)
  {
    cloudfs_info("=== Shutting down deduplication system ===");

    if (save_segment_table() != 0)
    {
      cloudfs_error("Failed to save segment table");
    }

    if (global_rabin)
    {
      rabin_free(&global_rabin);
      global_rabin = nullptr;
    }

    cloudfs_info("Segment table saved, %zu entries", segment_table.size());
  }
  cloud_destroy();
}

/**
 * The function checks if the given path exists on the SSD or if it is a cloud
 * file. If it exists on the SSD, it simply returns the file attributes. If it
 * is a cloud file, it loads the metadata from the proxy file and returns the
 * file attributes.
 */
int cloudfs_getattr(const char *path, struct stat *statbuf)
{
  memset(statbuf, 0, sizeof(*statbuf));

  // The special case for the root directory.
  if (strcmp(path, "/") == 0)
  {
    statbuf->st_mode = S_IFDIR | 0755;
    statbuf->st_nlink = 2;
    statbuf->st_uid = getuid();
    statbuf->st_gid = getgid();
    return 0;
  }

  // Get the SSD path.
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if the file exists on the SSD.
  if (lstat(ssd_path.c_str(), statbuf) == 0)
  {
    if (!S_ISDIR(statbuf->st_mode))
    {
      std::string tmp = ssd_path;
      // Check the special error case for the hidden files.
      if (should_hide_file(tmp))
      {
        return -ENOENT;
      }
    }
    return 0;
  }
  else
  {
    if (errno != ENOENT)
    {
      return -errno;
    }
  }

  // Check the proxy file.
  std::string proxy_path = get_proxy_path(ssd_path);

  struct stat pst;
  if (lstat(proxy_path.c_str(), &pst) == 0)
  {
    if (!is_cloud_file(proxy_path.c_str()))
    {
      cloudfs_error("Proxy exists but not marked as cloud.");
      return -EIO;
    }

    // Load the metadata.
    if (load_metadata_from_proxy(proxy_path.c_str(), statbuf) != 0)
    {
      cloudfs_error("Failed to load xattr from proxy.");
      return -EIO;
    }

    // cloudfs_info("Get file %s size %zu", proxy_path.c_str(), statbuf->st_size);
    statbuf->st_mode = (statbuf->st_mode & ~S_IFMT) | S_IFREG;
    statbuf->st_nlink = pst.st_nlink;
    return 0;
  }
  else
  {
    if (errno != ENOENT)
    {
      return -errno;
    }
  }
  return -ENOENT;
}

/**
 * Opens a directory for reading.
 */
int cloudfs_opendir(const char *path, struct fuse_file_info *fi)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  DIR *dp = opendir(ssd_path.c_str());
  if (!dp)
  {
    cloudfs_error("Failed to open directory");
    return -errno;
  }

  // Allocate directory handle.
  cloudfs_dir_handle_t *dh = new cloudfs_dir_handle_t;
  dh->dp = dp;
  dh->ssd_path = ssd_path;
  fi->fh = (uint64_t)dh;

  return 0;
}

/**
 * This function is used to read the contents of a directory. It will return
 * all the files and subdirectories in the given directory.
 */
int cloudfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                    off_t offset, struct fuse_file_info *fi)
{
  cloudfs_dir_handle_t *dh = (cloudfs_dir_handle_t *)fi->fh;
  if (!dh)
  {
    cloudfs_error("Invalid directory handle");
    return -EIO;
  }

  // Move the pointer to the requested offset.
  if (offset != 0)
  {
    seekdir(dh->dp, offset);
  }

  // Add "." and "..".
  filler(buf, ".", NULL, 0);
  filler(buf, "..", NULL, 0);

  struct dirent *de;
  while ((de = readdir(dh->dp)) != NULL)
  {
    std::string name(de->d_name);

    // Skip "." and "..".
    if (name == "." || name == "..")
    {
      continue;
    }

    // Filter the special directories.
    if (name == "lost+found")
    {
      continue;
    }

    // Hide temp files.
    if (is_temp_file(name))
    {
      continue;
    }

    if (is_proxy_file(name))
    {
      // Get the name without the prefix.
      std::string shown_name = name.substr(PROXY_PREFIX_LEN);
      if (!shown_name.empty())
        filler(buf, shown_name.c_str(), NULL, 0);
      continue;
    }

    filler(buf, name.c_str(), NULL, 0);
  }

  return 0;
}

/**
 * Creates a new directory on the file system.
 */
int cloudfs_mkdir(const char *path, mode_t mode)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  if (mkdir(ssd_path.c_str(), mode) == -1)
  {
    cloudfs_error("Failed to create directory");
    return -errno;
  }

  return 0;
}

/**
 * Removes a directory from the file system.
 */
int cloudfs_rmdir(const char *path)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  if (rmdir(ssd_path.c_str()) == -1)
  {
    cloudfs_error("Failed to remove directory");
    return -errno;
  }

  return 0;
}

/**
 * This function is called when a directory is no longer referenced by
 * the file system. It is responsible for cleaning up any resources
 * allocated by the cloudfs_mkdir function.
 */
int cloudfs_releasedir(const char *path, struct fuse_file_info *fi)
{
  cloudfs_dir_handle_t *dh = (cloudfs_dir_handle_t *)fi->fh;
  if (dh)
  {
    closedir(dh->dp);
    delete dh;
  }

  return 0;
}

/**
 * The function creates a new regular file on the SSD with the given
 * path and permissions.
 */
int cloudfs_mknod(const char *path, mode_t mode, dev_t dev)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Only regular files are supported.
  if (!S_ISREG(mode))
  {
    cloudfs_error("Only regular files are supported");
    return -ENOTSUP;
  }

  // Create the file.
  int fd = open(ssd_path.c_str(), O_CREAT | O_EXCL | O_WRONLY, mode);
  if (fd == -1)
  {
    cloudfs_error("Failed to create file");
    return -errno;
  }

  close(fd);
  return 0;
}

/**
 * Opens a file for reading or writing. If the file is on the SSD, this function
 * opens the file directly. If the file is in the cloud, this function downloads
 * the file from the cloud, opens a temporary file for the cloud file.
 */
int cloudfs_open(const char *path, struct fuse_file_info *fi)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Allocate file handle.
  cloudfs_file_handle_t *fh = new cloudfs_file_handle_t;
  fh->fuse_path = path;
  fh->ssd_path = ssd_path;
  fh->is_dirty = false;
  fh->original_size = 0;

  // Check if file exists on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    int fd = open(ssd_path.c_str(), fi->flags);
    if (fd == -1)
    {
      delete fh;
      cloudfs_error("Failed to open SSD file");
      return -errno;
    }

    fh->fd = fd;
    fh->location = SSD;
    fh->original_size = stbuf.st_size;
    fi->fh = (uint64_t)fh;

    return 0;
  }

  // Check proxy file.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0 && is_cloud_file(proxy_path.c_str()))
  {
    // Get original file size from proxy metadata
    struct stat proxy_stat;
    memset(&proxy_stat, 0, sizeof(proxy_stat));
    load_metadata_from_proxy(proxy_path.c_str(), &proxy_stat);
    off_t file_size = proxy_stat.st_size;

    // Initialize the deduped file handle.
    if (!state_.no_dedup)
    {
      std::vector<FileSegment> segments;
      if (load_segments_from_proxy(proxy_path.c_str(), segments) == 0 && !segments.empty())
      {
        // Create the temp sparse file for reading the segments.
        std::string temp_path = get_temp_path(ssd_path);
        int temp_fd = open(temp_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0600);

        if (temp_fd < 0)
        {
          delete fh;
          cloudfs_error("Failed to create temp file for deduped file");
          return -errno;
        }

        // Set the logic size of the temp sparse data file.
        if (ftruncate(temp_fd, file_size) != 0)
        {
          close(temp_fd);
          unlink(temp_path.c_str());
          delete fh;
          cloudfs_error("Failed to set temp file size");
          return -errno;
        }

        fh->segments = segments;
        fh->fd = temp_fd;
        fh->location = TEMP;
        fh->ssd_path = temp_path;
        fh->is_deduped = true;
        fh->original_size = file_size;

        fi->fh = (uint64_t)fh;

        return 0;
      }
    }

    // Get cloud key from xattr.
    char cloud_key[PATH_MAX];
    ssize_t size = getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY,
                            cloud_key, sizeof(cloud_key));
    if (size <= 0)
    {
      delete fh;
      cloudfs_error("Failed to get cloud key from proxy");
      return -EIO;
    }

    // Create a temp file for the cloud file.
    std::string temp_path = get_temp_path(ssd_path);

    if (download_file_from_cloud(cloud_key, temp_path.c_str()) != 0)
    {
      delete fh;
      cloudfs_error("Failed to download from cloud");
      return -EIO;
    }

    // Open temp file.
    int fd = open(temp_path.c_str(), fi->flags);
    if (fd == -1)
    {
      unlink(temp_path.c_str());
      delete fh;
      cloudfs_error("Failed to open temp file");
      return -errno;
    }

    fh->fd = fd;
    fh->location = TEMP;
    fh->ssd_path = temp_path;
    fh->is_deduped = false;
    fh->original_size = file_size;
    fi->fh = (uint64_t)fh;

    return 0;
  }

  delete fh;
  cloudfs_error("File not found");
  return -ENOENT;
}

/**
 * Reads data from an open file.
 * If the file is not deduplicated, it will read directly from the SSD file.
 * If the file is deduplicated, it will download the needed segments from the cloud
 * and read from the temporary file.
 */
int cloudfs_read(const char *path, char *buf, size_t size, off_t offset,
                 struct fuse_file_info *fi)
{
  cloudfs_file_handle_t *fh = (cloudfs_file_handle_t *)fi->fh;
  if (!fh)
  {
    cloudfs_error("Invalid file handle");
    return -EIO;
  }

  std::vector<FileSegment> new_segments = fh->segments;
  for (int i = 0; i < new_segments.size(); i++)
  {
    if (i + 1 < new_segments.size())
      assert(new_segments[i + 1].offset == new_segments[i].offset + new_segments[i].length);
    // cloudfs_info("Segment %d start from %ld, size %ld, md5: %s", i, new_segments[i].offset, new_segments[i].length, new_segments[i].md5_hash.c_str());
  }

  if (!fh->is_deduped || state_.no_dedup)
  {
    ssize_t bytes_read = pread(fh->fd, buf, size, offset);
    if (bytes_read == -1)
    {
      cloudfs_error("pread failed");
      return -errno;
    }
    return bytes_read;
  }

  off_t read_start = offset;
  off_t read_end = offset + size;

  int first_needed = -1;
  int last_needed = -1;

  // Find the related segments.
  find_affected_segment_range(fh, read_start, read_end, &first_needed, &last_needed);

  if (first_needed == -1)
  {
    cloudfs_error("No segments overlap with read range");
    return 0;
  }

  // Judge whether the sparse temp files's size will exceed the thershold.
  if (should_clear_temp_file(fh, first_needed, last_needed))
  {
    // cloudfs_info("File %s Clearing temp file before read", path);

    // Clear the sparse temp file.
    if (clear_entire_temp_file(fh) != 0)
    {
      cloudfs_error("Failed to clear temp file");
      return -EIO;
    }
  }

  // Download the needed segments.
  for (int i = first_needed; i <= last_needed; i++)
  {
    if (download_segment(fh, i) != 0)
    {
      cloudfs_error("Failed to download segment.");
      return -EIO;
    }
  }

  // Read the data from the temp sparse file.
  ssize_t bytes_read = pread(fh->fd, buf, size, offset);

  if (bytes_read < 0)
  {
    cloudfs_error("pread failed on temp file");
    return -errno;
  }

  return bytes_read;
}

/**
 * Write data to a file.
 * If the file is not deduplicated, it will write directly to the SSD file.
 * If the file is deduplicated, it will download the needed segments from the cloud
 * and write in the temporary file. Then the function will resegment the affected
 * data and upload the new segments to the cloud. The file's segment list will be updated.
 */
int cloudfs_write(const char *path, const char *buf, size_t size, off_t offset,
                  struct fuse_file_info *fi)
{
  // cloudfs_info("Write %ld at offset %ld for file %s", size, offset, path);
  cloudfs_file_handle_t *fh = (cloudfs_file_handle_t *)fi->fh;
  if (!fh)
  {
    cloudfs_error("Invalid file handle");
    return -EIO;
  }

  if (!fh->is_deduped && (state_.no_dedup || fh->location != SSD))
  {
    ssize_t bytes_written = pwrite(fh->fd, buf, size, offset);
    if (bytes_written == -1)
    {
      cloudfs_error("pwrite failed");
      return -errno;
    }
    fh->is_dirty = true;
    return bytes_written;
  }

  bool append = false;
  if (fh->location == SSD)
  {
    // Directly write to SSD files.
    ssize_t bytes_written = pwrite(fh->fd, buf, size, offset);
    if (bytes_written == -1)
    {
      cloudfs_error("pwrite failed");
      return -errno;
    }
    fh->is_dirty = true;

    // Check whether the file needs to be uploaded into the cloud.
    struct stat stbuf;
    if (fstat(fh->fd, &stbuf) == 0)
    {
      if (stbuf.st_size > state_.threshold)
      {
        // cloudfs_info("SSD file exceeded threshold after write, migrating immediately");
        close(fh->fd);
        fh->fd = -1;

        if (!state_.no_dedup)
        {
          // Migrate with dedup.
          if (migrate_to_cloud_with_dedup(fh->ssd_path.c_str(),
                                          fh->fuse_path.c_str()) != 0)
          {
            cloudfs_error("Failed to migrate with dedup");
            fh->fd = open(fh->ssd_path.c_str(), O_RDWR);
            return bytes_written;
          }

          // Convert the dedup ssd file to temp files.
          if (convert_to_temp_after_dedup_migration(fh) != 0)
          {
            cloudfs_error("Failed to convert to temp file");
            return -EIO;
          }
        }
        else
        {
          // Migrate without dedup.
          if (migrate_to_cloud(fh->ssd_path.c_str(),
                               fh->fuse_path.c_str()) != 0)
          {
            cloudfs_error("Failed to migrate");
            fh->fd = open(fh->ssd_path.c_str(), O_RDWR);
            return bytes_written;
          }

          // Convert the non-dedup ssd file to temp files.
          if (convert_to_temp_after_no_dedup_migration(fh) != 0)
          {
            cloudfs_error("Failed to convert to temp file");
            return -EIO;
          }
        }
      }
    }

    std::vector<FileSegment> new_segments = fh->segments;
    for (int i = 0; i < new_segments.size(); i++)
    {
      if (i + 1 < new_segments.size())
        assert(new_segments[i + 1].offset == new_segments[i].offset + new_segments[i].length);
      // cloudfs_info("Segment %d start from %ld, size %ld, md5: %s", i, new_segments[i].offset, new_segments[i].length, new_segments[i].md5_hash.c_str());
    }

    return bytes_written;
  }

  if (fh->is_deduped && !state_.no_dedup)
  {
    off_t write_start = offset;
    off_t write_end = offset + size;

    // Find all the related segments.
    int first_affected = -1;
    int last_affected = -1;
    find_affected_segment_range(fh, write_start, write_end,
                                &first_affected, &last_affected);

    if (first_affected == -1)
    {

      if (fh->segments.empty())
      {
        cloudfs_error("Cannot write to empty deduped file");
        return -EINVAL;
      }

      const FileSegment &last_seg = fh->segments.back();
      off_t file_end = last_seg.offset + last_seg.length;

      if (write_start == file_end)
      {
        // Append in the file tail.
        // cloudfs_info("Detected append at file end (offset=%ld)", write_start);

        append = true;
        first_affected = fh->segments.size() - 1;
        last_affected = fh->segments.size() - 1;

        off_t new_file_size = write_end;
        if (ftruncate(fh->fd, new_file_size) != 0)
        {
          cloudfs_error("Failed to extend temp file size");
          return -errno;
        }

        fh->original_size = new_file_size;
      }
      else if (write_start > file_end)
      {
        cloudfs_error("Write beyond file end with gap not supported.");
        return -EINVAL;
      }
      else
      {
        cloudfs_error("Write range within file but no overlapping segments");
        return -EIO;
      }
    }

    int download_start = first_affected;
    int download_end = last_affected;

    if (!append)
    {
      // Add the segement before the first affected and the segment after the last affected.
      download_start = std::max(0, first_affected - 1);
      download_end = std::min((int)fh->segments.size() - 1,
                              last_affected + 1);
    }

    // Clear the temp file if needed.
    if (should_clear_temp_file(fh, download_start, download_end))
    {
      // cloudfs_info("Clearing temp file before write");

      if (clear_entire_temp_file(fh) != 0)
      {
        cloudfs_error("Failed to clear temp file");
        return -EIO;
      }
    }

    // Download all the needed segments.
    for (int i = download_start; i <= download_end; i++)
    {
      if (download_segment(fh, i) != 0)
      {
        cloudfs_error("Failed to download segment.");
        return -EIO;
      }
    }

    // Execute the write.
    ssize_t bytes_written = pwrite(fh->fd, buf, size, offset);
    if (bytes_written != (ssize_t)size)
    {
      cloudfs_error("pwrite failed.");
      return bytes_written < 0 ? -errno : -EIO;
    }

    // Re-segment the data.
    off_t reseg_start_offset = fh->segments[download_start].offset;
    off_t reseg_end_offset = fh->segments[download_end].offset +
                             fh->segments[download_end].length;

    if (write_end > reseg_end_offset)
    {
      reseg_end_offset = write_end;
    }

    size_t reseg_size = reseg_end_offset - reseg_start_offset;

    char *reseg_data = nullptr;
    if (read_data_from_temp_file(fh->fd, reseg_start_offset, reseg_size,
                                 &reseg_data) != 0)
    {
      cloudfs_error("Failed to read data for re-segmentation");
      return -EIO;
    }

    std::vector<FileSegment> new_segments;
    int ret = segment_data_with_rabin(reseg_data, reseg_size,
                                      reseg_start_offset, new_segments);
    free(reseg_data);

    if (ret != 0 || new_segments.empty())
    {
      cloudfs_error("Rabin segmentation failed or produced no segments");
      return -EIO;
    }

    std::vector<std::string> old_segment_md5s;
    for (int i = download_start; i <= download_end; i++)
    {
      old_segment_md5s.push_back(fh->segments[i].md5_hash);
    }

    // Upload the new segments.
    batch_upload_segments_from_fd(fh->fd, new_segments);

    // Reduce the count of the previous segments.
    for (const auto &old_md5 : old_segment_md5s)
    {
      bool should_delete = false;
      remove_segment_reference(old_md5, should_delete);

      if (should_delete)
      {
        std::string cloud_key = get_segment_cloud_key(old_md5);

        if (delete_file_from_cloud(cloud_key.c_str()) != 0)
        {
          cloudfs_error("Failed to delete segment from cloud");
        }
      }
    }

    // Update the fh's segment vector.
    std::vector<FileSegment> final_segments;
    for (int i = 0; i < download_start; i++)
    {
      final_segments.push_back(fh->segments[i]);
    }

    for (const auto &new_seg : new_segments)
    {
      final_segments.push_back(new_seg);
    }

    for (int i = download_end + 1; i < (int)fh->segments.size(); i++)
    {
      final_segments.push_back(fh->segments[i]);
    }

    fh->segments = final_segments;
    for (int i = 0; i < final_segments.size(); i++)
    {
      if (i + 1 < final_segments.size())
        assert(final_segments[i + 1].offset == final_segments[i].offset + final_segments[i].length);
      // cloudfs_info("Segment %d start from %ld, size %ld, md5: %s", i, final_segments[i].offset, final_segments[i].length, final_segments[i].md5_hash.c_str());
    }

    // Update the segments in the proxy file.
    std::string fuse_path(fh->fuse_path);
    std::string ssd_path = get_ssd_path(fuse_path);
    std::string proxy_path = get_proxy_path(ssd_path);

    if (save_segments_to_proxy(proxy_path.c_str(), fh->segments) != 0)
    {
      cloudfs_error("Failed to save segments to proxy file");
    }

    segment_table_dirty = true;

    if (write_end > fh->original_size)
    {
      fh->original_size = write_end;
      // cloudfs_info("File size increased to %ld bytes", fh->original_size);
    }

    // Update the metadata in the proxy file.
    struct stat new_stat;
    memset(&new_stat, 0, sizeof(new_stat));
    if (load_metadata_from_proxy(proxy_path.c_str(), &new_stat) == 0)
    {
      new_stat.st_size = fh->original_size;
      save_metadata_to_proxy(proxy_path.c_str(), &new_stat, "");
    }

    fh->is_dirty = true;

    return bytes_written;
  }
}

/**
 * Releases an open file. If the file was modified while it was open and its
 * size exceeds the threshold, it will be migrated to the cloud. If the file
 * was already in the cloud, its metadata will be updated.
 */
int cloudfs_release(const char *path, struct fuse_file_info *fi)
{
  // cloudfs_info("Release file %s", path);
  cloudfs_file_handle_t *fh = (cloudfs_file_handle_t *)fi->fh;
  if (!fh)
  {
    return 0;
  }
  struct stat stbuf;
  fstat(fh->fd, &stbuf);
  close(fh->fd);

  // Handle temp file.
  if (fh->location == TEMP)
  {
    // If the file was modified, upload it to the cloud.
    if (fh->is_dirty)
    {
      // Get original paths.
      std::string fuse_path(fh->fuse_path);
      std::string original_ssd_path = get_ssd_path(fuse_path);
      std::string proxy_path = get_proxy_path(original_ssd_path);

      if (fh->is_deduped && !state_.no_dedup)
      {

        struct stat new_stat;
        memset(&new_stat, 0, sizeof(new_stat));

        // Update the metadata in the proxy file.
        load_metadata_from_proxy(proxy_path.c_str(), &new_stat);

        new_stat.st_size = fh->original_size;
        save_metadata_to_proxy(proxy_path.c_str(), &new_stat, "");

        // cloudfs_info("The fils %s size is %ld while closing", path, fh->original_size);

        std::vector<FileSegment> final_segments = fh->segments;
        for (int i = 0; i + 1 < final_segments.size(); i++)
        {
          assert(final_segments[i + 1].offset == final_segments[i].offset + final_segments[i].length);
        }
        save_segment_table();
      }
      else
      {
        char cloud_key[PATH_MAX];
        ssize_t key_size = getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY,
                                    cloud_key, sizeof(cloud_key));

        if (key_size > 0)
        {
          // Update the final file in the cloud.
          if (upload_file_to_cloud(fh->ssd_path.c_str(), cloud_key) != 0)
          {
            cloudfs_error("Failed to upload file to cloud");
            delete fh;
            return -EIO;
          }

          struct stat new_stat;
          if (stat(fh->ssd_path.c_str(), &new_stat) == 0)
          {
            save_metadata_to_proxy(proxy_path.c_str(), &new_stat, cloud_key);
          }
        }
      }
    }

    // Delete temp file.
    unlink(fh->ssd_path.c_str());
    delete fh;
    return 0;
  }

  // Handle SSD file and check if needs migration.
  if (fh->location == SSD)
  {
    if (stbuf.st_size > state_.threshold)
    {
      if (!state_.no_dedup)
      {
        if (migrate_to_cloud_with_dedup(fh->ssd_path.c_str(),
                                        fh->fuse_path.c_str()) != 0)
        {
          cloudfs_error("Failed to migrate SSD file with dedup in release");
        }
      }
      else
      {
        if (migrate_to_cloud(fh->ssd_path.c_str(),
                             fh->fuse_path.c_str()) != 0)
        {
          cloudfs_error("Failed to migrate SSD file in release");
        }
      }
    }
  }

  delete fh;
  return 0;
}

/**
 * Unlinks a file. If the file is on the SSD, it will be simply deleted. If the
 * file is in the cloud, it will be deleted from the cloud and its proxy file
 * will be deleted.
 */
int cloudfs_unlink(const char *path)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    if (unlink(ssd_path.c_str()) == -1)
    {
      cloudfs_error("Failed to unlink SSD file");
      return -errno;
    }
    return 0;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0 && is_cloud_file(proxy_path.c_str()))
  {
    if (!state_.no_dedup)
    {
      std::vector<FileSegment> segments;
      if (load_segments_from_proxy(proxy_path.c_str(), segments) == 0 &&
          !segments.empty())
      {
        // Reduce the reference count of the segments.
        remove_segments_references(segments);

        if (segment_table_dirty)
        {
          save_segment_table();
        }

        if (unlink(proxy_path.c_str()) == -1)
        {
          cloudfs_error("Failed to unlink proxy file");
          return -errno;
        }

        return 0;
      }
    }

    char cloud_key[PATH_MAX];
    ssize_t size = getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY,
                            cloud_key, sizeof(cloud_key));

    // Delete from cloud.
    if (size > 0)
    {
      delete_file_from_cloud(cloud_key);
    }

    // Delete proxy file.
    if (unlink(proxy_path.c_str()) == -1)
    {
      cloudfs_error("Failed to unlink proxy file");
      return -errno;
    }

    return 0;
  }

  cloudfs_error("File not found");
  return -ENOENT;
}

/**
 * Migrates a cloud file back to the SSD after truncation. It first downloads the segments
 * of the file from the cloud and writes them to the SSD file. It then truncates the SSD
 * file to the new size and updates the metadata of the SSD file to match the
 * original file. Finally, it deletes the proxy file and the segments from the cloud.
 */
int migrate_cloud_file_back_to_ssd_after_truncate(const char *proxy_path,
                                                  const char *ssd_path,
                                                  off_t newsize)
{
  if (!state_.no_dedup)
  {
    std::vector<FileSegment> old_segments;
    if (load_segments_from_proxy(proxy_path, old_segments) == 0 &&
        !old_segments.empty())
    {
      int ssd_fd = open(ssd_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
      if (ssd_fd < 0)
      {
        cloudfs_error("Failed to create SSD file");
        return -errno;
      }

      // Download the segments from the cloud and write them to the SSD file.
      for (const auto &seg : old_segments)
      {
        if (seg.offset >= newsize)
        {
          break;
        }

        char *seg_data = nullptr;
        size_t seg_size = 0;

        if (download_segment_from_cloud(seg.md5_hash, &seg_data, &seg_size) == 0)
        {
          size_t write_size = seg_size;
          if (seg.offset + seg_size > (size_t)newsize)
          {
            write_size = newsize - seg.offset;
          }

          pwrite(ssd_fd, seg_data, write_size, seg.offset);
          free(seg_data);
        }
        else
        {
          close(ssd_fd);
          unlink(ssd_path);
          cloudfs_error("Failed to download segment for migration back");
          return -EIO;
        }
      }

      // Truncate the SSD file to the new size.
      if (ftruncate(ssd_fd, newsize) != 0)
      {
        close(ssd_fd);
        unlink(ssd_path);
        return -errno;
      }

      close(ssd_fd);

      // Reduce the reference count of the segments.
      remove_segments_references(old_segments);

      save_segment_table();

      if (unlink(proxy_path) != 0)
      {
        cloudfs_error("Failed to delete proxy file");
      }

      struct stat proxy_stat;
      memset(&proxy_stat, 0, sizeof(proxy_stat));
      load_metadata_from_proxy(proxy_path, &proxy_stat);

      chmod(ssd_path, proxy_stat.st_mode & 0777);
      chown(ssd_path, proxy_stat.st_uid, proxy_stat.st_gid);

      return 0;
    }
  }

  // For the no-dedup case, we only need to download the file from the cloud.
  char cloud_key[PATH_MAX];
  ssize_t key_size = getxattr(proxy_path, XATTR_CLOUD_KEY,
                              cloud_key, sizeof(cloud_key));
  if (key_size <= 0)
  {
    cloudfs_error("Failed to get cloud key");
    return -EIO;
  }

  std::string ssd_path_str(ssd_path);
  std::string temp_path = get_temp_path(ssd_path_str);

  if (download_file_from_cloud(cloud_key, temp_path.c_str()) != 0)
  {
    cloudfs_error("Failed to download file");
    return -EIO;
  }

  // Truncate the file to the new size.
  if (truncate(temp_path.c_str(), newsize) != 0)
  {
    unlink(temp_path.c_str());
    return -errno;
  }

  // Rename the temp file to the SSD file.
  if (rename(temp_path.c_str(), ssd_path) != 0)
  {
    unlink(temp_path.c_str());
    cloudfs_error("Failed to rename temp to SSD");
    return -errno;
  }

  // Delete the cloud file.
  if (delete_file_from_cloud(cloud_key) != 0)
  {
    cloudfs_error("Failed to delete cloud file");
  }

  if (unlink(proxy_path) != 0)
  {
    cloudfs_error("Failed to delete proxy file");
  }

  struct stat proxy_stat;
  memset(&proxy_stat, 0, sizeof(proxy_stat));
  load_metadata_from_proxy(proxy_path, &proxy_stat);

  chmod(ssd_path, proxy_stat.st_mode & 0777);
  chown(ssd_path, proxy_stat.st_uid, proxy_stat.st_gid);

  return 0;
}

/**
 * Truncates a file to a specified size. If the file is on the SSD, it will be
 * truncated directly. If the file is in the cloud, it will be downloaded to
 * a temporary location, truncated, and then uploaded back to the cloud.
 * If the file is now small enough to fit on the SSD, it will be moved back to
 * the SSD and its proxy file and cloud copy will be deleted.
 */
int cloudfs_truncate(const char *path, off_t newsize)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    if (truncate(ssd_path.c_str(), newsize) == -1)
    {
      cloudfs_error("Failed to truncate SSD file");
      return -errno;
    }

    // Check if file needs migration after truncate.
    struct stat new_stat;
    if (stat(ssd_path.c_str(), &new_stat) == 0)
    {
      if (new_stat.st_size > state_.threshold)
      {
        migrate_to_cloud(ssd_path.c_str(), path);
      }
    }

    return 0;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0 && is_cloud_file(proxy_path.c_str()))
  {
    if (newsize <= state_.threshold)
    {
      return migrate_cloud_file_back_to_ssd_after_truncate(
          proxy_path.c_str(), ssd_path.c_str(), newsize);
    }

    if (!state_.no_dedup)
    {
      // Update the file's segment list.
      std::vector<FileSegment> old_segments;
      if (load_segments_from_proxy(proxy_path.c_str(), old_segments) != 0 ||
          old_segments.empty())
      {
        cloudfs_error("Failed to load segments from proxy");
        return -EIO;
      }

      std::vector<FileSegment> segments_to_keep;
      off_t covered_size = 0;

      // Find the segments within the new size.
      for (const auto &seg : old_segments)
      {
        if (seg.offset < newsize)
        {
          segments_to_keep.push_back(seg);
          covered_size = seg.offset + seg.length;
        }
      }

      std::string temp_path = get_temp_path(ssd_path);
      int temp_fd = open(temp_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0600);
      if (temp_fd < 0)
      {
        cloudfs_error("Failed to create temp file");
        return -errno;
      }

      if (ftruncate(temp_fd, covered_size) != 0)
      {
        close(temp_fd);
        unlink(temp_path.c_str());
        return -errno;
      }

      for (const auto &seg : segments_to_keep)
      {
        char *seg_data = nullptr;
        size_t seg_size = 0;

        if (download_segment_from_cloud(seg.md5_hash, &seg_data, &seg_size) == 0)
        {
          pwrite(temp_fd, seg_data, seg_size, seg.offset);
          free(seg_data);
        }
        else
        {
          close(temp_fd);
          unlink(temp_path.c_str());
          cloudfs_error("Failed to download segment for truncate");
          return -EIO;
        }
      }

      if (ftruncate(temp_fd, newsize) != 0)
      {
        close(temp_fd);
        unlink(temp_path.c_str());
        return -errno;
      }

      close(temp_fd);

      // Re-segment the truncated file.
      std::vector<FileSegment> new_segments;
      if (newsize > 0)
      {
        if (segment_file_with_rabin(temp_path.c_str(), new_segments) != 0)
        {
          unlink(temp_path.c_str());
          cloudfs_error("Failed to re-segment truncated file");
          return -EIO;
        }
      }

      // Upload the new segments to the cloud.
      int fd = open(temp_path.c_str(), O_RDONLY);
      if (fd < 0)
      {
        cloudfs_error("Failed to open file for reading segment");
        return -errno;
      }
      batch_upload_segments_from_fd(fd, new_segments);

      close(fd);

      remove_segments_references(old_segments);

      save_segments_to_proxy(proxy_path.c_str(), new_segments);

      struct stat new_stat;
      memset(&new_stat, 0, sizeof(new_stat));
      load_metadata_from_proxy(proxy_path.c_str(), &new_stat);
      new_stat.st_size = newsize;

      struct timespec now;
      clock_gettime(CLOCK_REALTIME, &now);
      new_stat.st_mtime = now.tv_sec;
      new_stat.st_mtim.tv_nsec = now.tv_nsec;
      new_stat.st_ctime = now.tv_sec;
      new_stat.st_ctim.tv_nsec = now.tv_nsec;

      save_metadata_to_proxy(proxy_path.c_str(), &new_stat, "");

      save_segment_table();

      unlink(temp_path.c_str());

      return 0;
    }

    // Get cloud key.
    char cloud_key[PATH_MAX];
    ssize_t size = getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY,
                            cloud_key, sizeof(cloud_key));
    if (size <= 0)
    {
      cloudfs_error("Failed to get cloud key");
      return -EIO;
    }

    // Download file to temp location.
    std::string temp_path = get_temp_path(ssd_path);
    if (download_file_from_cloud(cloud_key, temp_path.c_str()) != 0)
    {
      cloudfs_error("Failed to download file for truncate");
      return -EIO;
    }

    // Truncate temp file.
    if (truncate(temp_path.c_str(), newsize) == -1)
    {
      unlink(temp_path.c_str());
      cloudfs_error("Failed to truncate temp file");
      return -errno;
    }

    // Upload the temp file back to cloud.
    if (upload_file_to_cloud(temp_path.c_str(), cloud_key) != 0)
    {
      unlink(temp_path.c_str());
      cloudfs_error("Failed to upload truncated file");
      return -EIO;
    }

    // Update metadata.
    struct stat new_stat;
    stat(temp_path.c_str(), &new_stat);
    save_metadata_to_proxy(proxy_path.c_str(), &new_stat, cloud_key);

    unlink(temp_path.c_str());

    return 0;
  }

  cloudfs_error("File not found");
  return -ENOENT;
}

/**
 * Sets the access and modification times of a file.
 * If the file is on the SSD, it directly sets the times of the file.
 * If the file is in the cloud, it loads the metadata from the proxy file,
 * updates the times, saves the metadata back to the proxy file.
 */
int cloudfs_utimens(const char *path, const struct timespec tv[2])
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    if (utimensat(AT_FDCWD, ssd_path.c_str(), tv, 0) == -1)
    {
      cloudfs_error("Failed to set times on SSD file");
      return -errno;
    }
    return 0;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0 && is_cloud_file(proxy_path.c_str()))
  {
    // Load current metadata.
    struct stat cloud_stat;
    load_metadata_from_proxy(proxy_path.c_str(), &cloud_stat);

    // Update times.
    if (tv[0].tv_nsec != UTIME_OMIT)
    {
      cloud_stat.st_atime = tv[0].tv_sec;
      cloud_stat.st_atim.tv_nsec = tv[0].tv_nsec;
    }

    if (tv[1].tv_nsec != UTIME_OMIT)
    {
      cloud_stat.st_mtime = tv[1].tv_sec;
      cloud_stat.st_mtim.tv_nsec = tv[1].tv_nsec;
    }

    // Update the meteatda in the proxy file.
    char cloud_key[PATH_MAX];
    getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY, cloud_key, sizeof(cloud_key));
    save_metadata_to_proxy(proxy_path.c_str(), &cloud_stat, cloud_key);

    // Also update proxy file times.
    utimensat(AT_FDCWD, proxy_path.c_str(), tv, 0);

    return 0;
  }

  cloudfs_error("File not found");
  return -ENOENT;
}

/**
 * The function will check if the file is on the SSD or in the cloud.
 * If the file is on the SSD, it will directly check the file permissions.
 * If the file is in the cloud, it will load the file metadata from the proxy file,
 * and then check the permissions.
 */
int cloudfs_access(const char *path, int mode)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    int result = check_permission(&stbuf, mode);
    if (result != 0)
    {
      return result;
    }
    return 0;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0 && is_cloud_file(proxy_path.c_str()))
  {
    // Load metadata from proxy.
    struct stat cloud_stat;
    memcpy(&cloud_stat, &stbuf, sizeof(struct stat));
    load_metadata_from_proxy(proxy_path.c_str(), &cloud_stat);
    int result = check_permission(&cloud_stat, mode);
    if (result != 0)
    {
      return result;
    }
    return 0;
  }
  cloudfs_error("File not found");
  return -ENOENT;
}

/**
 * Changes the permissions of a file.
 * If the file is on the SSD, it directly changes the permissions of the file.
 * If the file is in the cloud, it loads the file metadata from the proxy file,
 * updates the permissions, saves the metadata back to the proxy file,
 * and also updates the permissions of the proxy file.
 */
int cloudfs_chmod(const char *path, mode_t mode)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    if (chmod(ssd_path.c_str(), mode) == -1)
    {
      cloudfs_error("Failed to chmod SSD file");
      return -errno;
    }
    return 0;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0 && is_cloud_file(proxy_path.c_str()))
  {
    // Load current metadata.
    struct stat cloud_stat;
    memset(&cloud_stat, 0, sizeof(cloud_stat));
    load_metadata_from_proxy(proxy_path.c_str(), &cloud_stat);

    // Update mode.
    cloud_stat.st_mode = (cloud_stat.st_mode & S_IFMT) | (mode & ~S_IFMT);

    // Update the meteatda in the proxy file.
    char cloud_key[PATH_MAX];
    getxattr(proxy_path.c_str(), XATTR_CLOUD_KEY, cloud_key, sizeof(cloud_key));
    save_metadata_to_proxy(proxy_path.c_str(), &cloud_stat, cloud_key);

    // Update proxy file permissions.
    chmod(proxy_path.c_str(), mode);

    return 0;
  }
  cloudfs_error("File not found");
  return -ENOENT;
}

/**
 * Creates a hard link to a file. If the source file is on the SSD, it simply
 * creates a hard link to the file. If the source file is in the cloud, it
 * creates a hard link to the proxy file.
 */
int cloudfs_link(const char *oldpath, const char *newpath)
{
  std::string old_fuse(oldpath);
  std::string new_fuse(newpath);
  std::string old_ssd = get_ssd_path(old_fuse);
  std::string new_ssd = get_ssd_path(new_fuse);

  // Check if source file is on SSD.
  struct stat stbuf;
  if (lstat(old_ssd.c_str(), &stbuf) == 0)
  {
    // Regular file on SSD, just create hard link.
    if (link(old_ssd.c_str(), new_ssd.c_str()) == -1)
    {
      cloudfs_error("Failed to create hard link");
      return -errno;
    }
    return 0;
  }

  // Check if source file is in cloud.
  std::string old_proxy = get_proxy_path(old_ssd);
  if (lstat(old_proxy.c_str(), &stbuf) == 0 && is_cloud_file(old_proxy.c_str()))
  {
    // Create hard link to proxy file.
    std::string new_proxy = get_proxy_path(new_ssd);
    if (link(old_proxy.c_str(), new_proxy.c_str()) == -1)
    {
      cloudfs_error("Failed to create hard link to proxy");
      return -errno;
    }
    return 0;
  }

  cloudfs_error("Source file not found");
  return -ENOENT;
}

/**
 * Retrieves the value of the extended attribute identified by name and
 * associated with the file at path. If the file is on the SSD, it will
 * directly retrieve the attribute value. If the file is in the cloud,
 * it will load the file metadata from the proxy file and retrieve the
 * attribute value.
 */
int cloudfs_getxattr(const char *path, const char *name, char *value, size_t size)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  ssize_t result = getxattr(ssd_path.c_str(), name, value, size);
  if (result >= 0)
  {
    return result;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  result = getxattr(proxy_path.c_str(), name, value, size);
  if (result >= 0)
  {
    return result;
  }

  return -errno;
}

/**
 * Sets the value of the extended attribute identified by name and
 * associated with the file at path. If the file is on the SSD, it will
 * directly set the attribute value. If the file is in the cloud,
 * it will load the file metadata from the proxy file and set the attribute
 * value.
 */
int cloudfs_setxattr(const char *path, const char *name, const char *value,
                     size_t size, int flags)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  // Check if file is on SSD.
  struct stat stbuf;
  if (lstat(ssd_path.c_str(), &stbuf) == 0)
  {
    if (setxattr(ssd_path.c_str(), name, value, size, flags) == -1)
    {
      cloudfs_error("Failed to set xattr on SSD file");
      return -errno;
    }
    return 0;
  }

  // Check if file is in cloud.
  std::string proxy_path = get_proxy_path(ssd_path);
  if (lstat(proxy_path.c_str(), &stbuf) == 0)
  {
    if (setxattr(proxy_path.c_str(), name, value, size, flags) == -1)
    {
      cloudfs_error("Failed to set xattr on proxy file");
      return -errno;
    }
    return 0;
  }

  return -ENOENT;
}

/**
 * Creates a symbolic link to a file. The function creates a symbolic link to
 * a file on the SSD. The target can be a file path on the SSD or in the
 * cloud.
 */
int cloudfs_symlink(const char *target, const char *linkpath)
{
  std::string link_fuse(linkpath);
  std::string link_ssd = get_ssd_path(link_fuse);

  // Create symlink on SSD.
  if (symlink(target, link_ssd.c_str()) == -1)
  {
    cloudfs_error("Failed to create symlink");
    return -errno;
  }

  return 0;
}

/**
 * The function reads the target of a symbolic link on the SSD.
 */
int cloudfs_readlink(const char *path, char *buf, size_t size)
{
  std::string fuse_path(path);
  std::string ssd_path = get_ssd_path(fuse_path);

  ssize_t len = readlink(ssd_path.c_str(), buf, size - 1);
  if (len == -1)
  {
    cloudfs_error("Failed to read symlink");
    return -errno;
  }

  buf[len] = '\0';
  return 0;
}

static struct fuse_operations cloudfs_operations;

int cloudfs_start(struct cloudfs_state *state,
                  const char *fuse_runtime_name)
{
  // This is where you add the VFS functions for your implementation of CloudFS.
  // You are NOT required to implement most of these operations, see the writeup
  //
  // Different operations take different types of parameters, see
  // /usr/include/fuse/fuse.h for the most accurate information
  //
  // In addition to this, the documentation for the latest version of FUSE
  // can be found at the following URL:
  // --- https://libfuse.github.io/doxygen/structfuse__operations.html
  cloudfs_operations.init = cloudfs_init;
  cloudfs_operations.destroy = cloudfs_destroy;
  cloudfs_operations.getattr = cloudfs_getattr;
  cloudfs_operations.opendir = cloudfs_opendir;
  cloudfs_operations.releasedir = cloudfs_releasedir;
  cloudfs_operations.mkdir = cloudfs_mkdir;
  cloudfs_operations.readdir = cloudfs_readdir;
  cloudfs_operations.rmdir = cloudfs_rmdir;
  cloudfs_operations.mknod = cloudfs_mknod;
  cloudfs_operations.read = cloudfs_read;
  cloudfs_operations.write = cloudfs_write;
  cloudfs_operations.open = cloudfs_open;
  cloudfs_operations.release = cloudfs_release;
  cloudfs_operations.unlink = cloudfs_unlink;
  cloudfs_operations.truncate = cloudfs_truncate;
  cloudfs_operations.utimens = cloudfs_utimens;
  cloudfs_operations.getxattr = cloudfs_getxattr;
  cloudfs_operations.setxattr = cloudfs_setxattr;
  cloudfs_operations.access = cloudfs_access;
  cloudfs_operations.chmod = cloudfs_chmod;
  cloudfs_operations.link = cloudfs_link;
  cloudfs_operations.symlink = cloudfs_symlink;
  cloudfs_operations.readlink = cloudfs_readlink;
  cloudfs_operations.flag_utime_omit_ok = 1;

  int argc = 0;
  char *argv[10];
  argv[argc] = (char *)malloc(strlen(fuse_runtime_name) + 1);
  strcpy(argv[argc++], fuse_runtime_name);
  argv[argc] = (char *)malloc(strlen(state->fuse_path) + 1);
  strcpy(argv[argc++], state->fuse_path);
  argv[argc] = (char *)malloc(strlen("-s") + 1);
  strcpy(argv[argc++], "-s"); // set the fuse mode to single thread
  // argv[argc] = (char *) malloc(sizeof("-f") * sizeof(char));
  // argv[argc++] = "-f"; // run fuse in foreground

  // Initialize the cloudfs state and the log file.
  state_ = *state;
  log_file = fopen(LOG_FILE_PATH, "w");

  cloudfs_info("Cloudfs Initialization Over");
  cloudfs_info("fuse path: %s", state_.fuse_path);
  cloudfs_info("SSD path: %s", state_.ssd_path);
  cloudfs_info("Threshold: %d bytes", state_.threshold);
  cloudfs_info("Hostname: %s", state_.hostname);

  if (!state_.no_dedup)
  {
    cloudfs_info("=== Initializing deduplication system ===");
    segment_table_path = std::string(state_.ssd_path) + ".cloudfs_segment_table";

    cloudfs_info("Segment table path: %s", segment_table_path.c_str());
    cloudfs_info("Rabin parameters:");
    cloudfs_info("  Window size: %u bytes", state_.rabin_window_size);
    cloudfs_info("  Avg segment size: %u bytes", state_.avg_seg_size);
    cloudfs_info("  Min segment size: %u bytes", state_.min_seg_size);
    cloudfs_info("  Max segment size: %u bytes", state_.max_seg_size);

    if (load_segment_table() != 0)
    {
      cloudfs_error("Failed to load segment table");
    }

    global_rabin = rabin_init(state_.rabin_window_size,
                              state_.avg_seg_size,
                              state_.min_seg_size,
                              state_.max_seg_size);
    if (!global_rabin)
    {
      cloudfs_error("Failed to initialize Rabin fingerprinting");
    }
  }
  int fuse_stat = fuse_main(argc, argv, &cloudfs_operations, NULL);

  // Free allocated memory.
  for (int i = 0; i < argc; i++)
  {
    free(argv[i]);
  }

  return fuse_stat;
}
