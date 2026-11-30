#ifndef CONVENTION_H
#define CONVENTION_H

//Tamanhos dos campos da convenção, que têm de ser iguais no client e no servidor
#define MAX_STRING_SIZE        40                    
#define MAX_PATH_SIZE          1024                  
#define MAX_PIPE_PATH_LENGTH   40                    
#define MAX_VM_ID_STRING       (MAX_STRING_SIZE + 4) 
#define MAX_RESERVATIONS_ITEMS 32                   


//Opcodes
typedef enum {
  CONNECT = 1,
  DISCONNECT = 2,
  DEFINE = 3,
  RESERVE = 4,
  EXE = 5,
  LIST = 6,
  NOOP = 7
} Opcode;

#endif