#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include "datacenter_utils.h"
#include "parser.h"
#include "datacenter.h"
#include "constants.h"
#include "filesystem.h"
#include <sys/stat.h>
#include <string.h>
#include <stdbool.h>
#include "common.h"
#include <signal.h>

// Informação partilhada pelas worker threads.
typedef struct {
    DataCenter *dc;

    ConnectRequest request;  // Único lugar para deixar um pedido.
    bool has_request;        // Existe um pedido no buffer?
    size_t occupied;         // Clientes admitidos cuja sessão ainda não acabou.
    bool closed;             // A anfitriã terminou de receber pedidos.

    pthread_mutex_t mutex;
    pthread_cond_t can_consume;
    pthread_cond_t can_produce;
} RequestBuffer;


int init_request_buffer(RequestBuffer *buffer) {
	if (pthread_mutex_init(&buffer->mutex, NULL) != 0)	return 1;

    if (pthread_cond_init(&buffer->can_consume, NULL) != 0) {
        pthread_mutex_destroy(&buffer->mutex);
        return 1;
    }

    if (pthread_cond_init(&buffer->can_produce, NULL) != 0) {
        pthread_cond_destroy(&buffer->can_consume);
        pthread_mutex_destroy(&buffer->mutex);
        return 1;
    }

    return 0;
}


void process_client(DataCenter *dc, const ConnectRequest *request) {
	int request_fd = open(request->request_path, O_RDONLY);
	if (request_fd == -1) {
		perror(request->request_path);
		return;
	}
	int response_fd = open(request->response_path, O_WRONLY);
	if (response_fd == -1) {
		perror(request->response_path);
		close(request_fd);
		return;
	}
	// O cliente espera pela resposta ao CONNECT antes de enviar comandos.
	ConnectResponse response = {0};
	response.num_servers = dc->num_servers;
    response.ram = dc->servers[0].total.ram;
    response.disk = dc->servers[0].total.disk;
    response.cpus = dc->servers[0].total.cpu;
	bool end_client = write_all(response_fd, &response, sizeof(response)) != 1;
	// Estes dados pertencem apenas à sessão que esta worker está a atender.
	bool has_reserved = false;
    char pending_reservation_id[MAX_STRING_SIZE] = {0};
    char opcode;
	
}

/*
// Cada worker vai buscar um ficheiro .conf ainda não processado e executa os seus comandos.
static void *worker_thread(void *arg) {
    WorkerArgs *args = (WorkerArgs *)arg;
    while (1) {
        pthread_mutex_lock(&args->work_mutex);
        if (args->next_file >= args->conf_count) {
            pthread_mutex_unlock(&args->work_mutex);
            return NULL;
        }
        int i = args->next_file;
        args->next_file++;
        pthread_mutex_unlock(&args->work_mutex);
        char conf_path[MAX_PATH_SIZE];
        int written = snprintf(conf_path, sizeof(conf_path), "%s/%s", args->input_dir, args->conf_files[i]->d_name);
        if (written < 0 || (size_t)written >= sizeof(conf_path)) {
			pthread_mutex_lock(&args->dc->output_mutex);
            fprintf(stderr, "Configuration file path is too long.\n");
            pthread_mutex_unlock(&args->dc->output_mutex);
			pthread_mutex_lock(&args->work_mutex);
            args->error = 1;
            pthread_mutex_unlock(&args->work_mutex);
            return NULL;
        }

        int fd = open(conf_path, O_RDONLY);
        if (fd == -1) {
			pthread_mutex_lock(&args->dc->output_mutex);
            perror("open");
			pthread_mutex_unlock(&args->dc->output_mutex);
            pthread_mutex_lock(&args->work_mutex);
            args->error = 1;
            pthread_mutex_unlock(&args->work_mutex);
            return NULL;
        }
        process_commands(args->dc, fd);
        close(fd);
    }
}
*/


int main(int argc, char **argv){
	if (argc != 8) {
    fprintf(stderr, "Usage: %s <servers> <ram> <disk> <cpus> <local_cores> <max_clients> <register_fifo>\n", argv[0]);
    return 1;
  	}
	size_t servers;
	size_t ram;
	size_t disk;
	double cpu;
	size_t local_cores;
	size_t max_clients;

	if (parse_size_t_arg(argv[1], &servers) != 0 ||
			parse_size_t_arg(argv[2], &ram) != 0 ||
			parse_size_t_arg(argv[3], &disk) != 0 ||
			parse_double_arg(argv[4], &cpu) != 0 ||
			parse_size_t_arg(argv[5], &local_cores) != 0 ||
			parse_size_t_arg(argv[6], &max_clients) != 0 ||
			local_cores == 0 ||
			max_clients == 0) {
		fprintf(stderr, "Invalid command line arguments.\n");
		return 1;
	}
	char *register_fifo = argv[7];

	DataCenter dc;
	datacenter_init(&dc);	

	Resources resources = {
    .ram = ram,
    .disk = disk,
    .cpu = cpu
	};

	if(datacenter_configure(&dc, servers, &resources) != 0){
		fprintf(stderr, "Failed to configure Data Center.\n");
		return 1;
	}
	dc.local_cores = local_cores;

	if (mkfifo(register_fifo, S_IRUSR | S_IWUSR) == -1) {
    	perror("mkfifo");
    	return 1;
	}

	int register_fd = open(register_fifo, O_RDONLY);
	if (register_fd == -1) {
		perror("open");
		unlink(register_fifo);
		return 1;
	}
    
	int register_write_fd = open(register_fifo, O_WRONLY);
    if (register_write_fd == -1) {
        perror("open");
        close(register_fd);
        unlink(register_fifo);
        return 1;
    }

	pthread_t wait_thread;

	if (pthread_create(&wait_thread, NULL, vm_wait_thread, &dc) != 0) {
		close(register_write_fd);
		close(register_fd);
		unlink(register_fifo);
		datacenter_destroy(&dc);
		return 1;
	}

	ConnectRequest request;

    while ((read_all(register_fd, &request, sizeof(ConnectRequest))) == 1) {
        if (request.opcode != CONNECT) {
            fprintf(stderr, "Unexpected opcode on register FIFO.\n");
            continue;
        }

        int request_fd = open(request.request_path, O_RDONLY);
        if (request_fd == -1) {
            perror(request.request_path);
            continue;
        }

        int response_fd = open(request.response_path, O_WRONLY);
        if (response_fd == -1) {
            perror(request.response_path);
            close(request_fd);
            continue;
        }

        ConnectResponse response;
        response.result = 0;
        response.num_servers = dc.num_servers;
        response.ram = dc.servers[0].total.ram;
        response.disk = dc.servers[0].total.disk;
        response.cpus = dc.servers[0].total.cpu;

		// O cliente espera pela resposta ao CONNECT antes de enviar comandos.
        if (write_all(response_fd, &response, sizeof(ConnectResponse)) != 1) {
            close(request_fd);
            close(response_fd);
            continue;
        }

        
        char opcode;
        bool end_client = false;
		char session_reservation_id[MAX_STRING_SIZE] = {0};
		while (read_all(request_fd, &opcode, sizeof(char)) == 1) {
			switch (opcode) {
				case DISCONNECT: {
					end_client = true;
                    break;
                }

				case DEFINE: {
					// O opcode já foi lido. Falta receber a definição da VM.
					VMType vm_type;
					if (read_all(request_fd, &vm_type, sizeof(VMType)) != 1) {
						
                        break;
					}

					char result = 0;

					pthread_rwlock_rdlock(&dc.state_lock);
					pthread_mutex_lock(&dc.mutex);
					if (datacenter_define_VM(&dc, &vm_type) != 0) {
						result = 1;
					}
					pthread_mutex_unlock(&dc.mutex);
					pthread_rwlock_unlock(&dc.state_lock);

					// O cliente recebe 0 se a definição foi aceite e 1 se falhou.
                    if (write_all(response_fd, &result, sizeof(char)) != 1) {
					    break;
					}
					break;
                }
                case RESERVE: {
                    ReserveRequest reserve;
                    Reservation new_reservation = {0};
                    if (read_all(request_fd, &reserve, sizeof(ReserveRequest)) != 1) {
                        end_client = true;
						break;
                    }
                    strcpy(new_reservation.id, reserve.reservation_id);
                    new_reservation.items_count = reserve.items_count;

                    for(size_t i = 0; i < reserve.items_count; i++){
                        ReserveRequestItems item;
						if (read_all(request_fd, &item, sizeof(ReserveRequestItems)) != 1) {
						    end_client = true;
							break;
                        }
                        strcpy(new_reservation.items[i].vm_type_id, item.vm_type_id);
                        new_reservation.items[i].amount = item.amount;
                        new_reservation.items[i].server_id = item.server_id;
                    }
					// Se faltou algum item, sai do case sem tentar criar a reserva.
                    if (end_client) {
						break;
					}
					// Uma sessão só pode obter uma reserva.
					char result = 1;
					if (session_reservation_id[0] == '\0' && new_reservation.items_count > 0) {
						pthread_rwlock_rdlock(&dc.state_lock);
						result = (char) datacenter_reserve(&dc, &new_reservation);
						if (result == 0) {
							strcpy(session_reservation_id, new_reservation.id);
							// O LIST precisa de identificar quem reservou cada VM.
							for (size_t i = 0; i < new_reservation.num_vms; i++) {
								new_reservation.vms[i]->client_id = (int)request.client_id;
							}
						}
						pthread_rwlock_unlock(&dc.state_lock);
					}
					// Envia o resultado pelo FIFO de respostas do cliente.
					if (write_all(response_fd, &result, sizeof(result)) != 1) {
						end_client = true;
					}
					break;
				}
            
				case EXE: {
					char id[MAX_STRING_SIZE];
					char result;

					if (read_all(request_fd, id, sizeof(id)) != 1) {
						end_client = true;
						break;
					}

					pthread_rwlock_rdlock(&dc.state_lock);
					pthread_mutex_lock(&dc.mutex);
					result = (char) datacenter_execute(&dc, id);
					pthread_mutex_unlock(&dc.mutex);
					pthread_rwlock_unlock(&dc.state_lock);

					if (write_all(response_fd, &result, sizeof(result)) != 1) {
						end_client = true;
					}
					break;
				}

				case 6: {
					ListResponse lista = {0};

					// Mantém a contagem e a lista consistentes enquanto a wait thread
					// pode ter VMs terminadas para remover.
					pthread_rwlock_wrlock(&dc.state_lock);

					for (size_t i = 0; i < dc.num_servers; i++) {
						lista.num_vms += dc.servers[i].num_hosted_vms;
					}

					if (write_all(response_fd, &lista, sizeof(lista)) != 1) {
						end_client = true;
					}

					for (size_t i = 0; i < dc.num_servers && !end_client; i++) {
						Server *server = &dc.servers[i];

						for (size_t j = 0; j < server->num_hosted_vms; j++) {
							VM *vm = server->hosted_vms[j];
							ListResponseItem item = {0};

							strcpy(item.vm_id, vm->id);
							strcpy(item.vm_type_id, vm->type->id);
							item.client_id = vm->client_id;
							item.server_id = server->id;
							item.vm_state = (char) vm->state;

							if (write_all(response_fd, &item, sizeof(item)) != 1) {
								end_client = true;
								break;
							}
						}
					}

					pthread_rwlock_unlock(&dc.state_lock);
					break;
				}
				
                default:
					break;
                
            }
            if(end_client) break;
		}

        close(request_fd);
        close(response_fd);
    }

    close(register_write_fd);
    close(register_fd);
    unlink(register_fifo);
	pthread_mutex_lock(&dc.mutex);
	dc.shutting_down = 1;
	pthread_cond_signal(&dc.child_cond);
	pthread_mutex_unlock(&dc.mutex);
	pthread_join(wait_thread, NULL);
    datacenter_destroy(&dc);
    return 0;
}