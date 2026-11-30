#include "io.h"

#include <stdio.h>
#include <unistd.h>
#include <sys/types.h>

int read_all(int fd, void *buffer, size_t size) {
  size_t bytes_read = 0;
  while (bytes_read < size) {
    ssize_t result = read(fd, (char *)buffer + bytes_read, size - bytes_read);
    if (result == -1) {
      perror("Failed to read from pipe");
      return -1;
    } else if (result == 0) {
      return 0;
    }
    bytes_read += (size_t)result;
  }
  return 1;
}

int write_all(int fd, const void *buffer, size_t size) {
  size_t bytes_written = 0;
  while (bytes_written < size) {
    ssize_t result = write(fd, (const char *)buffer + bytes_written, size - bytes_written);
    if (result == -1) {
      perror("Failed to write to pipe");
      return -1;
    }
    bytes_written += (size_t)result;
  }
  return 1;
}