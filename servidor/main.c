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

// Mutex global para proteger o estado do datacenter
pthread_mutex_t dc_mutex = PTHREAD_MUTEX_INITIALIZER;

//PLACEMENT TEMPORARIO - explicar para que serve
typedef struct {
    //fifo de pedidos (de onde o servidor lê)
    int req_fd;
    //fifo de respostas (o servidor escreve)
    int resp_fd;
    //id recebido do connect
    unsigned int client_id;
    //1 se já fez a reserva com sucesso
    int has_reservation;
    //o id dessa reserva
    char reservation_id[MAX_STRING_SIZE];
} session;


static int handle_define(session *s, DataCenter *dc) {
    // ler o resto do pedido do client
    // id(40) + input_folder(1024) + exec_path(1024) + ram + disk + cpu
    char buf[MAX_STRING_SIZE + 2 * MAX_PATH_SIZE + 2 * sizeof(size_t) + sizeof(double)];
    if (read_all(s->req_fd, buf, sizeof(buf)) != 1) {
        return -1;
    }

    // separar os campos para uma VMType, onde vão ser postos os dados lidos
    VMType type;
    memset(&type, 0, sizeof(type));
    size_t offset = 0;

    memcpy(type.id, buf + offset, MAX_STRING_SIZE);
    type.id[MAX_STRING_SIZE - 1] = '\0';
    offset += MAX_STRING_SIZE;

    memcpy(type.input_folder, buf + offset, MAX_PATH_SIZE);
    type.input_folder[MAX_PATH_SIZE - 1] = '\0';
    offset += MAX_PATH_SIZE;

    memcpy(type.exec_path, buf + offset, MAX_PATH_SIZE);
    type.exec_path[MAX_PATH_SIZE - 1] = '\0';
    offset += MAX_PATH_SIZE;

    memcpy(&type.required.ram, buf + offset, sizeof(size_t));
    offset += sizeof(size_t);

    memcpy(&type.required.disk, buf + offset, sizeof(size_t));
    offset += sizeof(size_t);

    memcpy(&type.required.cpu, buf + offset, sizeof(double));

    // registar o tipo no data center
    pthread_mutex_lock(&dc_mutex);
    int ret = datacenter_define_VM(dc, &type);
    pthread_mutex_unlock(&dc_mutex);

    //responder: (char) result
    char result;
    if (ret == 0) {
        result = 0;
    } else {
        result = 1;
    }

    if (write_all(s->resp_fd, &result, sizeof(result)) != 1) {
        return -1;
    }
    return 0;
}

static int handle_reserve(session *s, DataCenter *dc){
    //cria uma reserva local, toda a zeros onde vão ser postos os dados lidos
    Reservation r;
    memset(&r, 0, sizeof(r));

    //parte fixa da reserva: reservation_id(40) + items_count(size_t)
    char fixed_part[MAX_STRING_SIZE + sizeof(size_t)];
    //caso o cliente tenha desaparecido
    if (read_all(s->req_fd, fixed_part, sizeof(fixed_part)) != 1) {
        return -1;            
    }

    //bytes 0-39: id da reserva
    memcpy(r.id, fixed_part, MAX_STRING_SIZE);
    r.id[MAX_STRING_SIZE - 1] = '\0';

    //bytes 40-47: número de itens
    memcpy(&r.items_count, fixed_part + MAX_STRING_SIZE, sizeof(size_t));

    //ver se o número de itens está entre 1 e 32 - MAX_RESERVATION_ITEMS
    if(r.items_count == 0 || r.items_count > MAX_RESERVATIONS_ITEMS){
        return -1;
    }

    //para cada item, ler os itens um de cada vez, separando-os em vm_type_id, amount e server_id
    for(size_t i = 0; i < r.items_count; i++){
        //lê cada item: vm_type_id(40) + amount(size_t) + server_id(size_t)
        char item[MAX_STRING_SIZE + 2 * sizeof(size_t)];
        //se o read_all der erro
        if (read_all(s->req_fd, item, sizeof(item)) != 1) {
            return -1;
        }

        size_t offset = 0;

        //tipo de VM - vm_type_id
        memcpy(r.items[i].vm_type_id, item + offset, MAX_STRING_SIZE);
        r.items[i].vm_type_id[MAX_STRING_SIZE - 1] = '\0';
        offset += MAX_STRING_SIZE;

        //quantidade - amount
        memcpy(&r.items[i].amount, item + offset, sizeof(size_t));
        offset += sizeof(size_t);

        //servidor - server_id
        memcpy(&r.items[i].server_id, item + offset, sizeof(size_t));
    }

    //se esta sessão já fez uma reserva com sucesso, não pode tentar outra
    int ret = 1;
    if(s -> has_reservation == 0){
        pthread_mutex_lock(&dc_mutex);

        //libertar recursos de VMs que já terminaram, antes de reservar
        reap_finished_vms(dc);

        //tentar reservar
        ret = datacenter_reserve(dc, &r);

        //se a reserva foi feita com sucesso - a funcao devolveu 0
        if(ret == 0){
            //se as VMs pertencem a este cliente, guarda o seu id em cada VM criada
            for(size_t j = 0; j < r.num_vms; j++){
                r.vms[j] -> client_id = (int) s -> client_id;
            }
            //guarda esta reserva na sessão (com os dados desta sessão)
            s -> has_reservation = 1;
            strcpy(s->reservation_id, r.id);
        }
        pthread_mutex_unlock(&dc_mutex);
    }
    //responder
    char result;
    if (ret == 0) {
        result = 0;
    } 
    else {
        result = 1;
    }
    if(write_all(s->resp_fd, &result, sizeof(result)) != 1) {
        return -1;
    }
    return 0;
}

static int handle_run(session *s, DataCenter *dc){
    //lê o id da reserva (40 bytes)
    char id[MAX_STRING_SIZE];
        //se o read_all der erro
        if (read_all(s->req_fd, id, sizeof(id)) != 1) {
            // o client desapareceu
            return -1;
        }
        id[MAX_STRING_SIZE - 1] = '\0';

        //como vai alterar o datacenter: bloqueia o data center e VMS terminadas
        pthread_mutex_lock(&dc_mutex);
        reap_finished_vms(dc);

        // confirma que a reserva existe e está PENDING
        //arrancar as VMs 
        int ret = datacenter_execute(dc, id);
        
        pthread_mutex_unlock(&dc_mutex);

        //resposta ao client
        char result;
        if (ret == 0) {
            result = 0;
        } else {
            result = 1;
        }

        if (write_all(s->resp_fd, &result, sizeof(result)) != 1) {
            return -1;
        }
    return 0;
}

static int handle_list(session *s, DataCenter *dc) {
    //bytes que cada VM ocupa na resposta:
    //vm_id(44) + vm_type_id(40) + client_id(int) + server_id(size_t) + vm_state(1)
    size_t entry_size = MAX_VM_ID_STRING + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t) + 1;

    // bloqueio do data center
    pthread_mutex_lock(&dc_mutex);
    // garante que as VMS que terminaram não aparecem na lista
    reap_finished_vms(dc);

    // contagem das VMS
    size_t num_vms = 0;
    for (size_t i = 0; i < dc->num_servers; i++) {
        // registar o num de VMS em num_vms
        num_vms += dc->servers[i].num_hosted_vms;
    }

    // alocar a resposta da dinâmica
    size_t total = 1 + sizeof(size_t) + num_vms * entry_size;
    char *resp = calloc(1, total);

    
    // caso se o calloc der erro
    if (resp == NULL) {
        pthread_mutex_unlock(&dc_mutex);

        char err[1 + sizeof(size_t)];
        memset(err, 0, sizeof(err));
        err[0] = 1;                  

        if (write_all(s->resp_fd, err, sizeof(err)) != 1) {
            return -1;
        }
        return 0;
    }

    //preencher agora o result e o num_vms
    size_t offset = 0;

    //result = 0 (sucesso)
    resp[offset] = 0;
    offset += 1;

    //num_vms
    memcpy(resp + offset, &num_vms, sizeof(size_t));
    offset += sizeof(size_t);

    //agora preencher cada VM para um total de num_vms
    for(size_t i = 0; i < dc->num_servers; i++){
        //só preencher as hosted_vms
        for (size_t j = 0; j < dc->servers[i].num_hosted_vms; j++){
            
            //tratar da vm em causa
            VM *vm = dc->servers[i].hosted_vms[j];

            //vm_id (44 bytes): copia o texto, o resto já está a '\0'
            memcpy(resp + offset, vm->id, strlen(vm->id));
            offset += MAX_VM_ID_STRING;

            //vm_type_id (40 bytes)
            memcpy(resp + offset, vm->type->id, strlen(vm->type->id));
            offset += MAX_STRING_SIZE;

            //client_id (int)
            memcpy(resp + offset, &vm->client_id, sizeof(int));
            offset += sizeof(int);

            //server_id (size_t)
            memcpy(resp + offset, &vm->server->id, sizeof(size_t));
            offset += sizeof(size_t);

            //vm_state (1 byte)
            resp[offset] = (char) vm->state;
            offset += 1;
        }
    }
    pthread_mutex_unlock(&dc_mutex);
    int write_int = write_all(s->resp_fd, resp, total);
    //libertar sempre, mesmo que a escrita falhe
    free(resp);                         

    if (write_int != 1) {
        return -1;
    }
    return 0;
}


//PLACEMENT TEMPORARIO - explicar o que faz
static void handle_session(session *s, DataCenter *dc){
    //ciclo infinito, pois o cliente pode enviar os pedidos que quiser
    while(1){
        char opcode;
        //se o read_all for diferente de 1, há dois casos:
        //0 = EOF, o cliente fechou/morreu
        //-1 = erro, ou seja, a sessão acabou
        if(read_all(s->req_fd, &opcode, sizeof(opcode)) != 1){
            return;
        }
        switch(opcode){
            case DEFINE:
                if (handle_define(s, dc) != 0) return;
                break;
            case RESERVE:
                if (handle_reserve(s, dc) != 0) return;
                break;
            case EXE:
                if (handle_run(s, dc) != 0) return;
                break;
            case LIST:
                if (handle_list(s, dc) != 0) return;
                break;
            //caso seja um comando de disconnect, retorna
            case DISCONNECT:
                return;
            default:
            //no caso de um opcode desconhecido, ignora
                break;
        }
    }
}

//PLACEMENT TEMPORARIO - explicar o que faz (usar static?)
static void session_cleanup(session *s, DataCenter *dc){

    //caso haja uma reserva feita com sucesso
    if (s->has_reservation){
        pthread_mutex_lock(&dc_mutex);

        //secção crítica - alterar elementos do data_center
        //percorrer todas as reservas para encontrar a reserva com o id pretendido
        for (size_t i = 0; i < dc->num_reservations; i++){

            Reservation *res = &dc->reservations[i];
            //caso o id seja encontrado
            if (strcmp(res->id, s->reservation_id) == 0){
                //e caso o estado seja RES_STATE_PENDING
                if (res->state == RES_STATE_PENDING){
                    //apaga a reserva
                    reservation_destroy(dc, res);
                }
                break;
            }
        }
        pthread_mutex_unlock(&dc_mutex);
    }
    
    //fechar o fifo de pedidos
    if(s -> req_fd != -1){
        close(s -> req_fd);
    }
    //fechar o fifo de respostas
        if (s->resp_fd != -1) {
        close(s->resp_fd);
    }
    //repor o estado das variáveis
    s->req_fd = -1;
    s->resp_fd = -1;
    s->has_reservation = 0;
}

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

    const char *reg_fifo_name = argv[7];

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

    //fica à espera de um pedido, no loop infinito a executar o read
    while(1){
        char opcode;
        if(read_all(fd_register, &opcode, sizeof(opcode)) != 1){
            continue;
        }
        //se o opcode n for o de connect
        if(opcode != CONNECT){
            continue;
        }
        //ler os 84 bytes (a seguir ao opcode) do pedido de connect para um buffer
        //req_path(40) + resp_path(40) + client_id(unsigned int)(4)
        char connect_req[2 * MAX_PIPE_PATH_LENGTH + sizeof(unsigned int)];
        if(read_all(fd_register, connect_req, sizeof(connect_req)) != 1){
            continue;
        }

        //vamos separar os campos do pedido para serem usados mais à frente
        char req_path[MAX_PIPE_PATH_LENGTH];
        char resp_path[MAX_PIPE_PATH_LENGTH];
        unsigned int client_id;
        size_t offset = 0;

        // caminho do FIFO de pedidos - req
        memcpy(req_path, connect_req + offset, MAX_PIPE_PATH_LENGTH);
        req_path[MAX_PIPE_PATH_LENGTH - 1] = '\0';
        offset += MAX_PIPE_PATH_LENGTH;

        // caminho do FIFO de respostas - resp
        memcpy(resp_path, connect_req + offset, MAX_PIPE_PATH_LENGTH);
        resp_path[MAX_PIPE_PATH_LENGTH - 1] = '\0';
        offset += MAX_PIPE_PATH_LENGTH;

        //id do cliente - client_id
        memcpy(&client_id, connect_req + offset, sizeof(unsigned int));

        //abrir o fifo de pedidos para leitura
        int req_fd = open(req_path, O_RDONLY); 
        //se falhar a abertura, continue
        if(req_fd == -1){
            continue;
        }

        //abrir o fifo de respostas para escrita
        int resp_fd = open(resp_path, O_WRONLY);
        //se falhar a abertura, fecha o de pedidos e continue
        if(resp_fd  == -1){
            close(req_fd);
            continue;
        }
        //vamos montar a resposta do servidor, ao pedido do cliente
        char response[1 + 3 * sizeof(size_t) + sizeof(double)];
        memset(response, 0, sizeof(response));
        size_t offset_resp = 0;

        // o resultado da resposta
        response[offset_resp] = 0;
        offset_resp +=1;

        //o numero de servidores
        memcpy(response + offset_resp, &dc.num_servers, sizeof(size_t));
        offset_resp += sizeof(size_t);

        //ram de cada servidor
        memcpy(response + offset_resp, &dc.servers[0].total.ram, sizeof(size_t));
        offset_resp += sizeof(size_t);

        //disk de cada servidor
        memcpy(response + offset_resp, &dc.servers[0].total.disk, sizeof(size_t));
        offset_resp += sizeof(size_t);

        //cpus
        memcpy(response + offset_resp, &dc.servers[0].total.cpu, sizeof(double));

        //enviar pelo fifo as respostas do cliente
        if(write_all(resp_fd, response, sizeof(response)) != 1){
            close(req_fd);
            close(resp_fd);
            //o servidor continua a atender outros clientes, n retorna 1 (não para)
            continue;
        }

        //atender o cliente até a sessão acabar
        session s;
        memset(&s, 0, sizeof(s));
        s.req_fd = req_fd;
        s.resp_fd = resp_fd;
        s.client_id = client_id;

        //fica aqui até o cliente fazer disconnect 
        handle_session(&s, &dc);
        //fecha os fifos deste cliente
        session_cleanup(&s, &dc);

        //vamos atender o cliente até a sua sessão acabar
        


    }
    
    
    //mais a frente: criar uma queue para atender os clientes de forma sequencial - n atender todos ao mm tempo

//#################################################################################################################################################
    // Configurar a fila para as worker threads
    // static ThreadPoolQueue queue;
    // queue.num_conf_files = num_conf_files;
    // queue.current_index = 0;
    // queue.input_dir = input_dir;
    // queue.dc = &dc;
    // queue.mutex = &dc_mutex;
    // pthread_mutex_init(&queue.queue_mutex, NULL);
    // for (size_t i = 0; i < num_conf_files; i++) {
    //     strcpy(queue.conf_files[i], conf_files[i]);
    // }

    // // Criar as worker threads com base no argumento <max_threads>
    // pthread_t *threads = malloc(max_threads * sizeof(pthread_t));
    // if (!threads) {
    //     perror("malloc threads");
    //     datacenter_destroy(&dc);
    //     return 1;
    // }

    // size_t created = 0;
    // for (size_t i = 0; i < max_threads; i++) {
    //     if (pthread_create(&threads[i], NULL, process_conf_file, &queue) != 0) {
    //         perror("pthread_create");
    //         break;
    //     }
    //     created++;
    // }

    /*
    // Aguardar que todas as worker threads concluam o processamento
    for (size_t i = 0; i < created; i++) {
        pthread_join(threads[i], NULL);
    }*/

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