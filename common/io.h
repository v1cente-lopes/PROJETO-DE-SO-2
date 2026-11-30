#ifndef IO_H
#define IO_H

#include <stddef.h>

/// Lê exatamente size bytes de fd.
/// @return 1 em sucesso, 0 em EOF, -1 em erro.
int read_all(int fd, void *buffer, size_t size);

/// Escreve exatamente size bytes em fd.
/// @return 1 em sucesso, -1 em erro.
int write_all(int fd, const void *buffer, size_t size);

#endif