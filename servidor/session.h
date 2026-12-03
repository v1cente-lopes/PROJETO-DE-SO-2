#ifndef SESSION_H
#define SESSION_H

#include <stddef.h>
#include "datacenter.h"
#include "constants.h"

#include <sys/types.h>

// um pedido de connect já lido do FIFO de registo, à espera de uma trabalhadora
typedef struct {
    char req_path[MAX_PIPE_PATH_LENGTH];
    char resp_path[MAX_PIPE_PATH_LENGTH]; 
    unsigned int client_id;
    pid_t client_pid;
} RequestConnect;

/**
 * Cria o buffer de pedidos e as max_clients tarefas trabalhadoras.
 * Chamar uma vez, antes de começar a ler o FIFO de registo.
 *
 * @return 0 em sucesso, 1 em erro.
 */
int sessions_init(size_t max_clients, DataCenter *dc);

/**
 * Entrega um pedido de connect às trabalhadoras.
 * Bloqueia se já existirem max_clients sessões ativas, até uma terminar.
 */
void sessions_submit(const RequestConnect *req);

#endif // SESSION_H