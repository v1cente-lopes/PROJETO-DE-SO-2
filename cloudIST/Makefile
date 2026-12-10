CC = gcc

CFLAGS = -g -std=c17 -D_POSIX_C_SOURCE=200809L \
		 -Wall -Werror -Wextra \
		 -Wcast-align -Wconversion -Wfloat-equal -Wformat=2 -Wnull-dereference -Wshadow -Wsign-conversion -Wswitch-enum -Wundef -Wunreachable-code -Wunused \
 		 -fsanitize=undefined
CFLAGS += -I../common -pthread

ifneq ($(shell uname -s),Darwin) # if not MacOS
	CFLAGS += -fmax-errors=5
endif

all: cloudIST

cloudIST: main.c constants.h ../common/convention.h parser.o datacenter.o datacenter_utils.o resources.o filesystem.o io.o session.o
	$(CC) $(CFLAGS) $(SLEEP) -o cloudIST main.c parser.o datacenter.o datacenter_utils.o resources.o filesystem.o io.o session.o -lm

io.o: ../common/io.c ../common/io.h
	$(CC) $(CFLAGS) -c ../common/io.c -o io.o

%.o: %.c %.h
	$(CC) $(CFLAGS) -c ${@:.o=.c}

run: cloudIST
	@./cloudIST

clean:
	rm -f *.o cloudIST

format:
	@which clang-format >/dev/null 2>&1 || echo "Please install clang-format to run this command"
	clang-format -i *.c *.h