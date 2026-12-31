#include "umb/table.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace umb {

MappedFile::MappedFile(const std::filesystem::path& path) {
  const auto fail = [&] { throw std::system_error(errno, std::generic_category(), path.string()); };
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) fail();
  struct Close {
    int fd;
    ~Close() { ::close(fd); }
  } close{fd};
  struct stat st;
  if (::fstat(fd, &st) != 0) fail();
  size_ = static_cast<size_t>(st.st_size);
  if (size_ == 0) return; // mmap rejects empty files
  void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
  if (p == MAP_FAILED) fail();
  data_ = p;
}

MappedFile::~MappedFile() {
  if (data_) ::munmap(data_, size_);
}

} // namespace umb
