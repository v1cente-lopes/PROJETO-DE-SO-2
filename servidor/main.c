#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include "parser.h"
#include "datacenter.h"
#include "datacenter_utils.h"
#include "constants.h"
#include "filesystem.h" // para usar o list_conf_files
#include <fcntl.h> // para poder usar o open() e as flags do open, como o O_RDONLY
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include "io.h"
#include <signal.h>

#include "session.h"

int main(int argc, char **argv) {

    //ignora o SIGPIPE, se a sessão do client terminar, evitando terminar o processo
    signal(SIGPIPE, SIG_IGN);
    if (argc != 8) {
        fprintf(stderr, "Usage: %s <servers> <ram> <disk> <cpus> <host_cores> <max_clients> <reg_fifo_name>\n", argv[0]);
        return 1;
    }
    // const char *input_dir = argv[6];

    // // Valida que input_dir existe e é uma diretoria
    // if (!path_exists(input_dir)) {
    //     fprintf(stderr, "Diretoria de entrada inválida.\n");
    //     return 1;
    // }

    // static char conf_files[MAX_CONF_FILES][MAX_STRING_SIZE];
    // size_t num_conf_files;

    /*
    // Obtém a lista de ficheiros .conf ordenados alfabéticamente
    if (list_conf_files(input_dir, conf_files, &num_conf_files) != 0) {
        fprintf(stderr, "Failed to list .conf files.\n");
        return 1;
    }
    */

    //declaração das variáveis para guardar os argumentos de linha de comando 
    size_t servers;
    size_t ram;
    size_t disk;
    double cpu;
    size_t host_cores;
    size_t max_clients;
    const char *reg_fifo_name = argv[7];


    if (parse_size_t_arg(argv[1], &servers) != 0 ||
        parse_size_t_arg(argv[2], &ram) != 0 ||
        parse_size_t_arg(argv[3], &disk) != 0 ||
        parse_double_arg(argv[4], &cpu) != 0 ||
        parse_size_t_arg(argv[5], &host_cores) != 0 ||
        parse_size_t_arg(argv[6], &max_clients) != 0 ||
        max_clients == 0 || host_cores == 0) {
        fprintf(stderr, "Invalid command line arguments.\n");
        return 1;
    }

    DataCenter dc;
    datacenter_init(&dc);

    Resources resources = {
        .ram = ram,
        .disk = disk,
        .cpu = cpu
    };

    if (datacenter_configure(&dc, servers, &resources) != 0) {
        fprintf(stderr, "Failed to configure Data Center.\n");
        datacenter_destroy(&dc);
        return 1;
    }
    
    dc.host_cores = host_cores;

    //mkfifo do de registo e damo open para a leitura, ficamo a ler do fifo ate chegar pedido de conexao
    //dps de processar o pedido atendemos o cliente, ou seja ver os fifos de peddo e resposta criado, e dps em vez de ler do de registo elmos do de pedido, criar uma funcao q processa cleine, q le do fifo de pedido para o de resposta
    
    //leitura do fifo de registo e ver se o pedido q veio do cleinte veio bem e dar parse aos fifos q veem a seguir

    //1 ficheiro por cliente ou argumento opcional


    //ler o fifo e ver se o connect veio bem, montar o fifo e processar o pedido de connect - (explorar buffer de produtor consumidor)
    //while enquanto le do buffer / fifo com read, que se bloqueia com o read até receber um pedido de connect

    //o servidor tem uma thread que processa o connect

    //primeiro e mkfifo, abrir o ficheiro q ta la dentro para letirua

    //1-conexao entre cliente e servidor
    //2- mais clientes - queues e multi sessoes - com threads para o max clientes, e semaforos para as queues

    //verificação do nome do fifo
    if(strlen(reg_fifo_name) >= MAX_PIPE_PATH_LENGTH){
        fprintf(stderr, "Register FIFO name is too long.\n");
        datacenter_destroy(&dc);
        return 1;
    }

    //vamos apagar um fifo antigo com o mesmo nome
    unlink(reg_fifo_name);

    //construir o fifo de registo
    if(mkfifo(reg_fifo_name, 0666) != 0){
        perror("mkfifo");
        datacenter_destroy(&dc);
        return 1;
    }
    
    //abre o fifo de registo
    int fd_register = open(reg_fifo_name, O_RDWR);
    //se a abertura deste fifo falhar, apagamos os anteriores
    if(fd_register == -1){
        perror("open register FIFO");
        unlink(reg_fifo_name);
        datacenter_destroy(&dc);
        return 1;
    }

    // criar o buffer e as max_clients trabalhadoras
    if (sessions_init(max_clients, &dc) != 0) {
        unlink(reg_fifo_name);
        datacenter_destroy(&dc);
        return 1;
    }

        //fica à espera de um pedido, no loop infinito a executar o read
    while(1){
        //ler a mensagem de connect inteira com um só read:
        //opcode(1) + req_path(40) + resp_path(40) + client_id(unsigned int) + client_pid(pid_t)
        //cada cliente envia o connect numa só escrita (< PIPE_BUF), que chega sempre inteira
        char msg[1 + 2 * MAX_PIPE_PATH_LENGTH + sizeof(unsigned int) + sizeof(pid_t)];
        ssize_t n = read(fd_register, msg, sizeof(msg));

        //se a mensagem vier incompleta (ou com lixo), é descartada
        //assim o servidor não fica bloqueado à espera do resto de um pedido que nunca chega
        if(n != (ssize_t) sizeof(msg)){
            continue;
        }

        //se o opcode n for o de connect
        if(msg[0] != CONNECT){
            continue;
        }

        //os campos do pedido começam a seguir ao opcode
        char *connect_req = msg + 1;

        //vamos separar os campos do pedido para serem usados mais à frente
        //separamos os campos para um RequestConnect
        RequestConnect req;
        memset(&req, 0, sizeof(req));
        size_t offset = 0;

        // caminho do FIFO de pedidos - req
        memcpy(req.req_path, connect_req + offset, MAX_PIPE_PATH_LENGTH);
        req.req_path[MAX_PIPE_PATH_LENGTH - 1] = '\0';
        offset += MAX_PIPE_PATH_LENGTH;

        // caminho do FIFO de respostas - resp
        memcpy(req.resp_path, connect_req + offset, MAX_PIPE_PATH_LENGTH);
        req.resp_path[MAX_PIPE_PATH_LENGTH - 1] = '\0';
        offset += MAX_PIPE_PATH_LENGTH;

        //id do cliente - client_id
        memcpy(&req.client_id, connect_req + offset, sizeof(unsigned int));
        offset += sizeof(unsigned int);

        //pid do cliente - client_pid
        memcpy(&req.client_pid, connect_req + offset, sizeof(pid_t));

        //entregar o pedido a uma trabalhadora
        sessions_submit(&req);
    
    }
    // Espera que as VMs ainda em execução terminem (e sejam destruídas)
    wait_for_all_vms(&dc);

    // Libertar recursos e destruir mutexes
    // free(threads);
    // pthread_mutex_destroy(&queue.queue_mutex);
    // pthread_mutex_destroy(&dc_mutex);

//#########################################################################################################

    datacenter_destroy(&dc);
    return 0;
}
