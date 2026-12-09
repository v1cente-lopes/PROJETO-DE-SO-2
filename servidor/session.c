#include "session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>

#include "datacenter_utils.h"
#include "io.h"
#include <time.h>
#include <signal.h>


pthread_mutex_t dc_mutex = PTHREAD_MUTEX_INITIALIZER;

//mutex do buffer
pthread_mutex_t buf_mutex = PTHREAD_MUTEX_INITIALIZER;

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
    //o pid do cliente
    pid_t client_pid;
} session;

// buffer produtor-consumidor de pedidos de connect
static RequestConnect *buffer = NULL;
//número de posições do array(=max_clients)
static size_t buf_size = 0;
//próxima posição onde a tarefa anfitriã escreve
static size_t buf_in = 0;
//próxima posição onde uma tarefa trabalhadora lê
static size_t buf_out = 0;
//pedidos no buffer à espera de uma trabalhadora
static size_t count = 0;
//clientes aceites e ainda não terminados (estão no buffer e em sessão)
static size_t slots_used = 0;


//trabalhadoras esperam quando buffer vazio
pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER;
//anfitriã tem de esperar - sem lugares

pthread_cond_t free_slots = PTHREAD_COND_INITIALIZER;

//estrutura com os dados para a thread do timeout
typedef struct{
    DataCenter *dc;
    char res_id[MAX_STRING_SIZE];
    unsigned int timeout;
    pid_t client_pid;
} TimeoutInfo;

//procurar uma reserva em execução pelo seu id
static Reservation *find_running_reservation(DataCenter *dc, const char *id) {
    for (size_t i = 0; i < dc->num_reservations; i++) {
        Reservation *res = &dc->reservations[i];
        if (strcmp(res->id, id) == 0 && res->state == RES_STATE_RUNNING)
            return res;
    }
    return NULL;
}

//envia o signal ao grupo de processos de cada VM a correr da reserva encontrada, no ciclo for
size_t send_SIGNAL(Reservation *res, int sig, pid_t *pgids){
    size_t n = 0;
    for(size_t i =  0; i < res -> num_vms; i++){
        VM *vm = res -> vms[i];
        //percorre todas as vms numa reserva desde que tenham o estado RUNNING e o pid seja maior
        if (vm != NULL && vm->state == VM_STATE_RUNNING && vm->pid > 0){
            //manda o SIGTERM ou o SIGKILL ao grupo de processos de pid - pid
            if (kill(-vm->pid, sig) == -1) {
                kill(vm->pid, sig);
            }
            //guarda o grupo para lhe poder enviar um sinal mais tarde
            if (pgids != NULL){
                pgids[n] = vm->pid;
            }
            n++;
        }
    }
    //devolve o número de VMs a quem enviou o sinal
    return n;
}

//dorme durante timeout segundos (tempo máximo, em q uma VM se deveria executar)
//quando acorda, e se a VM da reserva estiver a correr, manda SIGTERM
//se não terminar após 2s manda SIGKILL e envia o SIGUSR1 ao cliente
static void *timeout_thread(void *arg){
    TimeoutInfo *info = (TimeoutInfo *)arg;

    //dorme o tempo máximo
    struct timespec time = { .tv_sec = (time_t) info -> timeout, .tv_nsec = 0};
    while(nanosleep(&time, &time) == -1){}

    //vamos mexer numa reserva (pertence ao datacenter, portanto bloqueamo-lo)
    pthread_mutex_lock(&dc_mutex);
    reap_finished_vms(info -> dc);
    Reservation *res = find_running_reservation(info -> dc, info -> res_id);
    
    //se a reserva terminou sozinha, não faz nada
    if(res == NULL){
        pthread_mutex_unlock(&dc_mutex);
        free(info);
        return NULL;
    }

    //se a reserva está a correr (o tempo excedeu o máximo) vai lhe enviar SIGTERM
    //guardamos o client_pid para o avisar no fim
    pid_t client_pid = res -> client_pid;
    //manda o SIGTERM a todas as VMs a correr, guardando o grupo de processos de cada uma
    pid_t pgids[MAX_RESERVATION_VMS];
    //manda o sinal às VMs para terminarem
    size_t num_pgids = send_SIGNAL(res, SIGTERM, pgids);
    pthread_mutex_unlock(&dc_mutex);

    //dá 2 segundos às VMs para terminarem bem
    sleep(2);

    //aos grupos guardados, manda o SIGKILL
    for(size_t i = 0; i < num_pgids; i++){
        kill(-pgids[i], SIGKILL);
    }
    //recolhe e trata das VMs que terminaram
    pthread_mutex_lock(&dc_mutex);
    reap_finished_vms(info -> dc);
    pthread_mutex_unlock(&dc_mutex);
    
    //notifica o cliente de que as VMs foram terminadas - se ainda estiver ligado
    if(client_pid > 0){
        kill(client_pid, SIGUSR1);
    }

    //liberta os dados da thread
    free(info);
    return NULL;
}

//função que lança a timeout_thread
//recebe o id da reserva, lê o timeout e o PID dela e preenche TimeoutArgs, e depois cria a thread
static void launch_timeout_thread(DataCenter *dc, const char *id){
    Reservation *res = find_running_reservation(dc, id);
    if(res == NULL){
        return;
    }
    TimeoutInfo *info = malloc(sizeof(TimeoutInfo));
    //se o malloc falhar
    if(info == NULL){
        return;
    }
    //preencher os argumentos da timeout thread
    info -> dc = dc;
    strncpy(info -> res_id, id, MAX_STRING_SIZE - 1);
    info -> res_id[MAX_STRING_SIZE - 1] = '\0';
    info -> timeout = res -> timeout;
    info -> client_pid = res -> client_pid;

    pthread_t tid;
    //lança a thread de timeout com a informação da reserva, necessária para a thread funcionar
    if(pthread_create(&tid, NULL, timeout_thread, info) != 0){
        //a thread não foi criada: libertar aqui
        free(info); 
        return;
    }
    //a thread liberta os seus recursos sozinha quando terminar
    pthread_detach(tid);
}



int handle_define(session *s, DataCenter *dc) {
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

int handle_reserve(session *s, DataCenter *dc){
    //cria uma reserva local, toda a zeros onde vão ser postos os dados lidos
    Reservation r;
    memset(&r, 0, sizeof(r));

    //parte fixa da reserva: reservation_id(40) + items_count(size_t)
    char fixed_part[MAX_STRING_SIZE + sizeof(size_t) + sizeof(unsigned int)];
    //caso o cliente tenha desaparecido
    if (read_all(s->req_fd, fixed_part, sizeof(fixed_part)) != 1) {
        return -1;            
    }

    //bytes 0-39: id da reserva
    memcpy(r.id, fixed_part, MAX_STRING_SIZE);
    r.id[MAX_STRING_SIZE - 1] = '\0';

    //bytes 40-43: timeout
    memcpy(&r.timeout, fixed_part + MAX_STRING_SIZE, sizeof(unsigned int));

    //bytes 44-51: número de itens
    memcpy(&r.items_count, fixed_part + MAX_STRING_SIZE + sizeof(unsigned int), sizeof(size_t));

    //guardar o dono da reserva para o SIGUSR1
    r.client_pid = s -> client_pid;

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

int handle_run(session *s, DataCenter *dc){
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
        //trata das vms terminadas
        reap_finished_vms(dc);

        // confirma que a reserva existe e está PENDING
        //arrancar as VMs 
        int ret = datacenter_execute(dc, id);
        if(ret == 0){
            //chama a timeout_thread, só se o execute correu bem (se as VMs tiverem-se a executar)
            //dentro do mutex porque consultamos reservas - vigia o timeout desta reserva
            launch_timeout_thread(dc, id);
        }        
        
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

int handle_list(session *s, DataCenter *dc) {
    // bytes que cada VM ocupa na resposta:
    // vm_id(44) + vm_type_id(40) + client_id(int) + server_id(size_t) + vm_state(1)
    size_t entry_size = MAX_VM_ID_STRING + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t) + 1;

    pthread_mutex_lock(&dc_mutex);
    reap_finished_vms(dc);

    //Contar apenas as VMs pertencentes ao cliente desta sessão
    size_t num_vms = 0;
    for (size_t i = 0; i < dc->num_servers; i++) {
        for (size_t j = 0; j < dc->servers[i].num_hosted_vms; j++) {
            VM *vm = dc->servers[i].hosted_vms[j];
            // && vm->client_id == (int)s->client_id)
            if (vm != NULL) {
                num_vms++;
            }
        }
    }

    size_t total = 1 + sizeof(size_t) + num_vms * entry_size;
    char *resp = calloc(1, total);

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

    size_t offset = 0;
    resp[offset] = 0;
    offset += 1;

    memcpy(resp + offset, &num_vms, sizeof(size_t));
    offset += sizeof(size_t);

    // 2. Preencher apenas as VMs do próprio cliente
    for (size_t i = 0; i < dc->num_servers; i++) {
        for (size_t j = 0; j < dc->servers[i].num_hosted_vms; j++) {
            VM *vm = dc->servers[i].hosted_vms[j];
            // || vm->client_id != (int)s->client_id)
            if (vm == NULL) {
                continue;
            }

            // vm_id (44 bytes)
            size_t vm_id_len = strnlen(vm->id, MAX_VM_ID_STRING - 1);
            memcpy(resp + offset, vm->id, vm_id_len);
            offset += MAX_VM_ID_STRING;

            // vm_type_id (40 bytes)
            size_t type_id_len = strnlen(vm->type->id, MAX_STRING_SIZE - 1);
            memcpy(resp + offset, vm->type->id, type_id_len);
            offset += MAX_STRING_SIZE;

            // client_id (int)
            memcpy(resp + offset, &vm->client_id, sizeof(int));
            offset += sizeof(int);

            // server_id (size_t)
            memcpy(resp + offset, &vm->server->id, sizeof(size_t));
            offset += sizeof(size_t);

            // vm_state (1 byte)
            resp[offset] = (char)vm->state;
            offset += 1;
        }
    }

    pthread_mutex_unlock(&dc_mutex);

    int write_int = write_all(s->resp_fd, resp, total);
    free(resp);

    if (write_int != 1) {
        return -1;
    }
    return 0;
}

void handle_session(session *s, DataCenter *dc){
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

void session_cleanup(session *s, DataCenter *dc){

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
                    //apaga a reserva, se ela nunca arrancou, apaga-a
                    reservation_destroy(dc, res);
                }
                else{
                    //está a correr: mantém-se mas o cliente já não existe, por isso não é para enviar o SIGUSR1 no timeout
                    //serve para mais à frente, o pid ser 0 faz com que não se envie sinal a ninguém
                    res -> client_pid = 0;
                }
                //já encontrámos a reserva do cliente: para de procurar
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

//atende um cliente - abre os fifos, responde ao connect e trata a trata da sessão até ao fim
void serve_client(RequestConnect *req, DataCenter *dc){
    //abrir o fifo de pedidos para leitura
        int req_fd = open(req -> req_path, O_RDONLY); 
        //se falhar a abertura, continue
        if(req_fd == -1){
            return;
        }

        //abrir o fifo de respostas para escrita
        int resp_fd = open(req -> resp_path, O_WRONLY);
        //se falhar a abertura, fecha o de pedidos e continue
        if(resp_fd  == -1){
            close(req_fd);
            return;
        }
        //vamos montar a resposta do servidor, ao pedido do cliente
        char response[1 + 3 * sizeof(size_t) + sizeof(double)];
        memset(response, 0, sizeof(response));
        size_t offset_resp = 0;

        // o resultado da resposta
        response[offset_resp] = 0;
        offset_resp +=1;

        //o numero de servidores
        memcpy(response + offset_resp, &dc -> num_servers, sizeof(size_t));
        offset_resp += sizeof(size_t);

        //ram de cada servidor
        memcpy(response + offset_resp, &dc -> servers[0].total.ram, sizeof(size_t));
        offset_resp += sizeof(size_t);

        //disk de cada servidor
        memcpy(response + offset_resp, &dc -> servers[0].total.disk, sizeof(size_t));
        offset_resp += sizeof(size_t);

        //cpus
        memcpy(response + offset_resp, &dc -> servers[0].total.cpu, sizeof(double));

        //enviar pelo fifo as respostas do cliente
        if(write_all(resp_fd, response, sizeof(response)) != 1){
            close(req_fd);
            close(resp_fd);
            //o servidor continua a atender outros clientes, n retorna 1 (não para)
            return;
        }

        //atender o cliente até a sessão acabar
        session s;
        memset(&s, 0, sizeof(s));
        s.req_fd = req_fd;
        s.resp_fd = resp_fd;
        s.client_id = req -> client_id;
        s.client_pid = req -> client_pid;

        //fica aqui até o cliente fazer disconnect 
        handle_session(&s, dc);
        //fecha os fifos deste cliente
        session_cleanup(&s, dc);

        //vamos atender o cliente até a sua sessão acabar
}

void *worker_thread(void *arg){
    DataCenter *dc = (DataCenter *) arg;
    
    //a trabalhadora nunca termina, atende um cliente, volta ao início e espera pelo próximo    
    while (1) {
        //espera até haver pelo menos um pedido no buffer
        //bloqueia o buffer, para impedir que duas workers leiam o mesmo buf_out
        pthread_mutex_lock(&buf_mutex);
        //enquanto o buffer estiver vazio, esperar
        while(count == 0){
            pthread_cond_wait(&not_empty, &buf_mutex);
        }
        //sai do while quando há pelo menos um pedido, quando count != 0;
        RequestConnect req = buffer[buf_out];
        buf_out = (buf_out + 1) % buf_size;
        //menos um pedido à espera
        count--;
        //desbloqueamos antes de atender o cliente
        pthread_mutex_unlock(&buf_mutex);

        //atender o client
        serve_client(&req, dc);
        //quando a sessão do cliente termina: libertar um lugar

        pthread_mutex_lock(&buf_mutex);
        //há um lugar livre
        slots_used--;
        //sinaliza free_slots p6ara acordar a anfitriã se estiver à espera
        pthread_cond_signal(&free_slots);
        pthread_mutex_unlock(&buf_mutex);

    }
    return NULL;
}

void sessions_submit(const RequestConnect *req) {
    pthread_mutex_lock(&buf_mutex);

    //anfitriã bloqueia enquanto houver max_clients a ser atendidos
    while (slots_used == buf_size) {
        pthread_cond_wait(&free_slots, &buf_mutex);
    }

    //quando sai do while incrementa o slots_used- gasta lugar
    slots_used++;

    //pôr o pedido no buffer
    buffer[buf_in] = *req;
    buf_in = (buf_in + 1) % buf_size;
    count++;

    //sinaliza not_empty - acordar uma trabalhadora
    pthread_cond_signal(&not_empty);

    pthread_mutex_unlock(&buf_mutex);
}

int sessions_init(size_t max_clients, DataCenter *dc) {
    // criar o buffer com max_clients posições
    buf_size = max_clients;
    buffer = malloc(max_clients * sizeof(RequestConnect));
    if (buffer == NULL) {
        perror("malloc buffer");
        return 1;
    }

    // criar as max_clients trabalhadoras
    pthread_t *workers = malloc(max_clients * sizeof(pthread_t));
    if (workers == NULL) {
        perror("malloc workers");
        return 1;
    }
    for (size_t i = 0; i < max_clients; i++) {
        if (pthread_create(&workers[i], NULL, worker_thread, dc) != 0) {
            perror("pthread_create");
            return 1;
        }
    }
    return 0;
}