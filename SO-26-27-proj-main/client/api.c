#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>
#include "api.h"
#include "parser.h"
#include "filesystem.h"
#include <signal.h>

// Guarda os descritores e os caminhos dos FIFOs para fechar a sessão e remover os FIFOs.
static int request_fd = -1;
static int response_fd = -1;
static char request_path[MAX_PIPE_PATH_LENGTH];
static char response_path[MAX_PIPE_PATH_LENGTH];

// Ao receber SIGUSR1, avisa o cliente do timeout e remove os FIFOs antes de sair.
void cloudIst_handle_sigusr1(int sig) {
    if (sig != SIGUSR1) return;
    const char message[] = "Erro: recebido SIGUSR1. A desligar.\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    if (request_path[0] != '\0') {
        unlink(request_path);
        unlink(response_path);
    }
    _exit(1);
}


void pretty_print_cloud_specs(size_t num_servers, size_t ram, size_t disk, double cpus) {
    printf("╔══════════════════════════════════════════╗\n");
    printf("║         CloudIST - Connected!            ║\n");
    printf("╠══════════════════════════════════════════╣\n");
    printf("║                                          ║\n");
    printf("║  Servers       : %-24zu║\n", num_servers);
    printf("║  RAM / Server  : %-24zu║\n", ram);
    printf("║  Disk / Server : %-24zu║\n", disk);
    printf("║  CPUs / Server : %-24.2f║\n", cpus);
    printf("║                                          ║\n");
    printf("╚══════════════════════════════════════════╝\n");
    printf("\n");
}


char *convert_vm_state_to_string(VMState state) {
    switch (state) {
        case VM_STATE_RESERVED:   return "RESERVED";
        case VM_STATE_RUNNING:    return "RUNNING";
        case VM_STATE_TERMINATED: return "TERMINATED";
        default:                  return "UNKNOWN";
    }
}


void print_vm(char * vm_id, char * vm_type_id, size_t server_id, char vm_state) {
    printf("VM ID : %s | VM Type: %s | Server ID: %zu | State: %s\n",
                vm_id,
                vm_type_id,
                server_id,
                convert_vm_state_to_string((VMState) vm_state));
}

// O cliente cria os dois FIFOs privados. Se a ligação falhar, remove os que já criou.
int cloudIst_connect(char const* req_pipe_path, char const* resp_pipe_path, char const* server_pipe_path, unsigned int client_id) {
    if (request_fd >= 0) return 1;
    if (strlen(req_pipe_path) >= MAX_PIPE_PATH_LENGTH || strlen(resp_pipe_path) >= MAX_PIPE_PATH_LENGTH){
        perror("invalid path to new fifo");
        return 1;
    }
    if (mkfifo(req_pipe_path, S_IRUSR | S_IWUSR) == -1) {
        if (errno == EEXIST) {
            fprintf(stderr,"Path (%s) to fifo already exists.", req_pipe_path);
        }
        else{
            perror("[ERR]: mkfifo failed");
        }
        return 1;
    }
    if (mkfifo(resp_pipe_path, S_IRUSR | S_IWUSR) == -1) {
        if (errno == EEXIST) {
            fprintf(stderr,"Path (%s) to fifo already exists.", req_pipe_path);
        }
        else{
            perror("[ERR]: mkfifo failed");
        }
        unlink(req_pipe_path);
        return 1;
    }

    // A ponta de leitura temporária permite abrir a escrita antes de o servidor receber o CONNECT.
    int request_open_fd = open(req_pipe_path, O_RDWR);
    if (request_open_fd == -1) {
        perror(req_pipe_path);
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }

    request_fd = open(req_pipe_path, O_WRONLY);
    if (request_fd == -1) {
        perror(req_pipe_path);
        close(request_open_fd);
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }
    close(request_open_fd);

    // A ponta de escrita temporária permite abrir a leitura e evita EOF antes da resposta ao CONNECT.
    int response_keepalive_fd = open(resp_pipe_path, O_RDWR);
    if (response_keepalive_fd == -1) {
        perror(resp_pipe_path);
        close(request_fd);
        request_fd = -1;
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }

    response_fd = open(resp_pipe_path, O_RDONLY);
    if (response_fd == -1) {
        perror(resp_pipe_path);
        close(response_keepalive_fd);
        close(request_fd);
        request_fd = -1;
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }

    ConnectRequest request = {0};
    request.opcode = CONNECT;
    request.client_id = client_id;
    // O servidor usa este PID para enviar SIGUSR1 ao cliente em caso de timeout.
    request.client_pid = getpid();
    strcpy(request.request_path, req_pipe_path);
    strcpy(request.response_path, resp_pipe_path);

    int reg_fd = open(server_pipe_path, O_WRONLY);
    if (reg_fd == -1) {
        perror(server_pipe_path);
        close(response_keepalive_fd);
        close(request_fd);
        close(response_fd);
        request_fd = -1;
        response_fd = -1;
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }

    int sent = write_all(reg_fd, &request, sizeof(ConnectRequest));
    close(reg_fd);

    if (sent != 1) {
        close(response_keepalive_fd);
        close(request_fd);
        close(response_fd);
        request_fd = -1;
        response_fd = -1;
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }

    ConnectResponse response;
    if (read_all(response_fd, &response, sizeof(ConnectResponse)) != 1 || response.result != 0) {
        close(response_keepalive_fd);
        close(request_fd);
        close(response_fd);
        request_fd = -1;
        response_fd = -1;
        unlink(req_pipe_path);
        unlink(resp_pipe_path);
        return 1;
    }
    close(response_keepalive_fd);

    strcpy(request_path, req_pipe_path);
    strcpy(response_path, resp_pipe_path);

    pretty_print_cloud_specs(response.num_servers, response.ram, response.disk, response.cpus);
    return 0;
}

// Fecha e remove os FIFOs da sessão mesmo se o envio de DISCONNECT falhar.
int cloudIst_disconnect(void){
    if (request_fd == -1) return 1;

    char opcode = (char) DISCONNECT;
    int sent = write_all(request_fd, &opcode, sizeof(char));

    close(request_fd);
    close(response_fd);
    unlink(request_path);
    unlink(response_path);

    request_fd = -1;
    response_fd = -1;

    if (sent == 1) return 0;

    return 1;
}

// Envia o opcode seguido da definição da VM pelo FIFO de pedidos.
// O servidor devolve um byte pelo FIFO de respostas: 0 indica sucesso.
int cloudIst_define(VMType vm_type) {
    char opcode = (char) DEFINE;
    VMType pedido = {0};

    strcpy(pedido.id, vm_type.id);
    strcpy(pedido.input_folder, vm_type.input_folder);
    strcpy(pedido.exec_path, vm_type.exec_path);
    pedido.required = vm_type.required;

    if (write_all(request_fd, &opcode, sizeof (char)) != 1 || write_all(request_fd, &pedido, sizeof (VMType)) != 1) {
        return 1;
    }

    char result;
    if (read_all(response_fd, &result, sizeof (char)) != 1 || result != 0) {
        return 1;
    }

    return 0;
}


int cloudIst_reserve(Reservation reservation) {
    char opcode = (char) RESERVE;
    ReserveRequest pedido = {0};

    strcpy(pedido.reservation_id,reservation.id);
    pedido.items_count=reservation.items_count;
    pedido.timeout_seconds = reservation.timeout_seconds;
    // Envia o cabeçalho com o timeout em segundos, seguido dos itens da reserva
    if (write_all(request_fd, &opcode, sizeof (char)) != 1 || write_all(request_fd, &pedido, sizeof (ReserveRequest)) != 1) {
        return 1;
    }
    for (size_t i = 0; i < reservation.items_count; i++){
        ReserveRequestItems item = {0} ;
        strcpy(item.vm_type_id, reservation.items[i].vm_type_id);
        item.amount = reservation.items[i].amount;
        item.server_id = reservation.items[i].server_id;

        if (write_all(request_fd, &item, sizeof (ReserveRequestItems)) != 1) {
            return 1;
        }
    }
    // Depois de enviar todos os itens, espera pela resposta do servidor.
    char result;
    if (read_all(response_fd, &result, sizeof (char)) != 1 || result != 0) {
        return 1;
    }
    return 0;
}


int cloudIst_run(char *reservation_id) {
    char opcode = EXE;
    char id[MAX_STRING_SIZE] = {0};
    char result;
    // O ID ocupa um campo de tamanho fixo, com zeros a preencher o espaço restante
    strcpy(id, reservation_id);
    if (write_all(request_fd, &opcode, sizeof(char)) != 1 ||
        write_all(request_fd, id, sizeof(char) * MAX_STRING_SIZE) != 1 ||
        read_all(response_fd, &result, sizeof(char)) != 1) {
        return 1;
    }
    return result != 0;
}


int cloudIst_list_vms() {
    char opcode = LIST;
    ListResponse response;

    if (write_all(request_fd, &opcode, sizeof(char)) != 1 ||
        read_all(response_fd, &response, sizeof(ListResponse)) != 1 ||
        response.result != 0) {
        return 1;
    }

    for (size_t i = 0; i < response.num_vms; i++) {
        ListResponseItem item;
        if (read_all(response_fd, &item, sizeof(ListResponseItem)) != 1) return 1;
        print_vm(item.vm_id, item.vm_type_id, item.server_id, item.vm_state);
    }
    return 0;
}


int send_command(ParsedCommand *cmd) {

    switch (cmd->type) {
        case CMD_DEFINE:
            if (cloudIst_define(cmd->data.vmtype)) {
                fprintf(stderr, "Error defining VM type %s\n", cmd->data.vmtype.id);
            } else {
                fprintf(stdout, "Defined VM %s\n", cmd->data.vmtype.id);
            }
            break;

        case CMD_RESERVE:
            if (cloudIst_reserve(cmd->data.reservation)) {
                fprintf(stderr, "Error making reservation %s\n", cmd->data.reservation.id);
            } else {
                fprintf(stdout, "Reserved %s\n", cmd->data.reservation.id);
            }
            break;

        case CMD_EXECUTE:
            if (cloudIst_run(cmd->data.id)) {
                fprintf(stderr, "Failed to execute reservation %s.\n", cmd->data.id);
            } else {
                printf("Running reservation %s\n", cmd->data.id);
            }
            break;

        case CMD_LIST:
            if (cloudIst_list_vms()) {
                fprintf(stderr, "Failed to list VMs.\n");
            } else {
                printf("show list");
            }
            break;

        case CMD_WAIT:
            if (cmd->data.delay > 0) {
                printf("Waiting...\n");
                struct timespec delay = {
                    .tv_sec = (time_t)(cmd->data.delay / 1000U),
                    .tv_nsec = (long)(cmd->data.delay % 1000U) * 1000000L
                };
                nanosleep(&delay, NULL);
            }
            break;
            
        case CMD_EMPTY:
            break;

        case CMD_HELP: 
            break;

        case CMD_INVALID:
            return 1;

        case EOC:
            return 1;

    }

    return 0;
}