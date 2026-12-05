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

	ConnectRequest *requests;
    size_t capacity; 		 // Número de lugares no buffer.
	size_t insert_index; 	 // Posição onde a main coloca o próximo pedido.
	size_t remove_index; 	 // Posição de onde a worker retira o próximo pedido.
	size_t count;            // conta os CONNECT na fila
    size_t occupied;         // Clientes admitidos cuja sessão ainda não acabou.
    bool closed;             // A anfitriã terminou de receber pedidos.

    pthread_mutex_t mutex;	 // Protege a fila e os contadores de pedidos e sessões.
    pthread_cond_t can_consume; // As workers esperam aqui até haver um pedido na fila.
    pthread_cond_t can_produce; // A thread principal espera aqui até haver vaga para admitir um cliente.
} RequestBuffer;


/**
 * Allocates the request queue and initializes its mutex and condition variables.
 * On failure, releases any resources already initialized.
 *
 * @param buffer Request buffer whose counters have been initialized to zero.
 * @param max_clients Maximum number of queued and active clients combined.
 * @return 0 on success, or 1 on failure.
 */
int init_request_buffer(RequestBuffer *buffer, size_t max_clients) {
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

	buffer->requests = malloc(max_clients * sizeof(*buffer->requests));
	if (buffer->requests == NULL) {
        pthread_cond_destroy(&buffer->can_produce);
        pthread_cond_destroy(&buffer->can_consume);
        pthread_mutex_destroy(&buffer->mutex);
        return 1;
    }

    buffer->capacity = max_clients;
    return 0;
}


/**
 * Opens the FIFO and updates the highest descriptor while holding the mutex.
 * A child created between these two steps could inherit the FIFO and leave it open.
 *
 * @param dc Data center that tracks the highest descriptor.
 * @param path Path to the FIFO.
 * @param flags Access flags passed to open().
 * @return The open descriptor, or -1 on failure.
 */
int open_server_fifo(DataCenter *dc, const char *path, int flags) {
    pthread_mutex_lock(&dc->mutex);
    int fd = open(path, flags);
    if (fd > dc->highest_fifo_fd) {
        dc->highest_fifo_fd = fd;
    }
    pthread_mutex_unlock(&dc->mutex);
    return fd;
}


/**
 * Serves a client session through its request and response FIFOs.
 *
 * @param dc Data center shared by the workers.
 * @param request Connection request containing the FIFO paths and client identity.
 */
void process_client(DataCenter *dc, const ConnectRequest *request) {
	// Abre temporariamente cada FIFO com O_RDWR para que o open() definitivo
	// não bloqueie à espera de que o cliente abra a extremidade oposta.
	int temporary_fd = open_server_fifo(dc, request->request_path, O_RDWR);
	if (temporary_fd == -1) {
		return;
	}
	
	int request_fd = open_server_fifo(dc, request->request_path, O_RDONLY);
	if (request_fd == -1) {
		perror(request->request_path);
		close(temporary_fd);
		return;
	}
	close(temporary_fd);
	temporary_fd = open_server_fifo(dc, request->response_path, O_RDWR);
	if (temporary_fd == -1) {
		close(request_fd);
		return;
	}
	
	int response_fd = open_server_fifo(dc, request->response_path, O_WRONLY);
	if (response_fd == -1) {
		perror(request->response_path);
		close(temporary_fd);
		close(request_fd);
		return;
	}
	close(temporary_fd);
	// O cliente espera pela resposta ao CONNECT antes de enviar comandos.
	ConnectResponse response = {0};
	response.num_servers = dc->num_servers;
    response.ram = dc->servers[0].total.ram;
    response.disk = dc->servers[0].total.disk;
    response.cpus = dc->servers[0].total.cpu;
	bool end_connection = write_all(response_fd, &response, sizeof(response)) != 1;
	// Cada sessão pode fazer uma reserva. O ID é guardado para tratar o fim da sessão.
	bool has_reserved = false;
    char pending_reservation_id[MAX_STRING_SIZE] = {0};
    char opcode;
	while (!end_connection && read_all(request_fd, &opcode, sizeof(char)) == 1) {
		char result = 1;	
		switch (opcode) {
			case DISCONNECT: {
				end_connection = true;
                break;
            }
			case DEFINE: {
				// O opcode já foi lido. Falta receber a definição da VM.
				VMType vm_type;
				if (read_all(request_fd, &vm_type, sizeof(VMType)) != 1) {
					end_connection = true;
                    break;
				}
				pthread_rwlock_rdlock(&dc->state_lock);
				pthread_mutex_lock(&dc->mutex);
				result = datacenter_define_VM(dc, &vm_type) != 0;
				pthread_mutex_unlock(&dc->mutex);
				pthread_rwlock_unlock(&dc->state_lock);
				break;
            }
            case RESERVE: {
                ReserveRequest reserve;
                Reservation new_reservation = {0};
                if (read_all(request_fd, &reserve, sizeof(ReserveRequest)) != 1) {
                    end_connection = true;
					break;
                }
                strcpy(new_reservation.id, reserve.reservation_id);
                new_reservation.items_count = reserve.items_count;
				new_reservation.timeout_seconds = reserve.timeout_seconds;
				new_reservation.client_pid = request->client_pid;

                for(size_t i = 0; i < reserve.items_count; i++){
                    ReserveRequestItems item;
					if (read_all(request_fd, &item, sizeof(ReserveRequestItems)) != 1) {
						end_connection = true;
						break;
                    }
                    strcpy(new_reservation.items[i].vm_type_id, item.vm_type_id);
                    new_reservation.items[i].amount = item.amount;
                    new_reservation.items[i].server_id = item.server_id;
                }
				if (!end_connection && !has_reserved && new_reservation.items_count > 0) {
					pthread_rwlock_wrlock(&dc->state_lock);
					result = datacenter_reserve(dc, &new_reservation) != 0;
					if (result == 0) {
						has_reserved = true;
						strcpy(pending_reservation_id, new_reservation.id);
						// O LIST precisa de identificar quem reservou cada VM.
						for (size_t i = 0; i < new_reservation.num_vms; i++) {
							new_reservation.vms[i]->client_id = (int)request->client_id;
						}
					}
					pthread_rwlock_unlock(&dc->state_lock);
				}
				break;
			}
            
			case EXE: {
				char id[MAX_STRING_SIZE];
				if (read_all(request_fd, id, sizeof(id)) != 1) {
					end_connection = true;
					break;
				}
				pthread_rwlock_rdlock(&dc->state_lock);
				pthread_mutex_lock(&dc->mutex);
				result = datacenter_execute(dc, id) != 0;
				pthread_mutex_unlock(&dc->mutex);
				pthread_rwlock_unlock(&dc->state_lock);

				break;
			}

			case LIST: {
				ListResponse lista = {0};
				ListResponseItem *items = NULL;
				// Mantém o lock durante a contagem e a cópia para que a resposta seja consistente.
				pthread_rwlock_wrlock(&dc->state_lock);
				for (size_t i = 0; i < dc->num_servers; i++) {
					lista.num_vms += dc->servers[i].num_hosted_vms;
				}

				if (lista.num_vms > 0) {
					items = calloc(lista.num_vms, sizeof(*items));
                }
				size_t k = 0;
				for (size_t i = 0; i < dc->num_servers; i++) {
					Server *server = &dc->servers[i];
					for (size_t j = 0; j < server->num_hosted_vms; j++) {
						VM *vm = server->hosted_vms[j];
						strcpy(items[k].vm_id, vm->id);
						strcpy(items[k].vm_type_id, vm->type->id);
						items[k].client_id = vm->client_id;
						items[k].server_id = server->id;
						items[k].vm_state = (char)vm->state;
						k++;
					}
				}
				pthread_rwlock_unlock(&dc->state_lock);
				// Escreve no FIFO depois de libertar o lock, pois a escrita pode bloquear.
				end_connection = write_all(response_fd, &lista, sizeof(lista)) != 1;

				for (size_t i = 0; i < lista.num_vms && !end_connection; i++) {
					end_connection = write_all(response_fd, &items[i], sizeof(items[i])) != 1;
				}

				free(items);
				continue;  // O LIST já enviou a sua resposta completa.
			}
        }
        if (!end_connection) {
			end_connection = write_all(response_fd, &result, sizeof(result)) != 1;
        }	
	}
	// No fim da sessão, liberta a reserva se o cliente saiu antes de a executar.
	// Este bloco corre tanto após DISCONNECT como após uma saída abrupta.
	if (pending_reservation_id[0] != '\0') {
		pthread_rwlock_wrlock(&dc->state_lock);

		for (size_t i = 0; i < dc->num_reservations; i++) {
			Reservation *res = &dc->reservations[i];
			if (res->client_pid == request->client_pid && strcmp(res->id, pending_reservation_id) == 0) {
				if (res->state == RES_STATE_PENDING) {
					reservation_destroy(dc, res);
				} else {
					res->client_pid = 0;
				}
				break;
			}
    	}
		pthread_rwlock_unlock(&dc->state_lock);
	}
	close(request_fd);
    close(response_fd);
}


/**
 * Takes requests from the queue and serves one client at a time.
 * Exits once the queue is closed and all queued requests have been taken.
 *
 * @param arg Pointer to the shared request buffer.
 * @return NULL when the worker exits.
 */
void *worker_consumer_thread(void *arg) {
    RequestBuffer *buffer = arg;
    while (1) {
        pthread_mutex_lock(&buffer->mutex);
        while (buffer->count == 0 && !buffer->closed) {
            pthread_cond_wait(&buffer->can_consume, &buffer->mutex);
        }
		// Se a fila continua vazia, a main já a fechou.
        if (buffer->count == 0) {
            pthread_mutex_unlock(&buffer->mutex);
            return NULL;
        }
		// Copia o pedido antes de libertar o mutex: a thread principal pode reutilizar esta posição.
        ConnectRequest request = buffer->requests[buffer->remove_index];
        buffer->remove_index = (buffer->remove_index + 1) % buffer->capacity;
        buffer->count--;
		pthread_mutex_unlock(&buffer->mutex);
		// Atende o cliente sem manter o mutex da fila, para que outras threads possam usá-la.
        process_client(buffer->dc, &request);
		// A vaga fica disponível quando a sessão termina. Avisa a thread principal.
        pthread_mutex_lock(&buffer->mutex);
		// A vaga só fica disponível quando process_client() termina.
        buffer->occupied--;
        pthread_cond_signal(&buffer->can_produce);
        pthread_mutex_unlock(&buffer->mutex);
    }
}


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

	// Ignora SIGPIPE para que a worker possa tratar o erro de escrita
	// se o cliente fechar o FIFO de respostas.
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		perror("signal SIGPIPE");
		return 1;
	}

	dc.local_cores = local_cores;

	if (mkfifo(register_fifo, S_IRUSR | S_IWUSR) == -1) {
    	perror("mkfifo");
    	return 1;
	}

	// Cria o buffer vazio, com zero clientes admitidos e aberto a novos pedidos.
	RequestBuffer buffer = {0};
    buffer.dc = &dc;

	if (init_request_buffer(&buffer, max_clients) != 0) {
        fprintf(stderr, "Failed to initialize request buffer.\n");
        unlink(register_fifo);
        return 1;
    }
	pthread_t wait_thread;
    bool wait_started = pthread_create(&wait_thread, NULL, vm_wait_thread, &dc) == 0;
	pthread_t *workers = NULL;
    size_t created = 0;
    int status = 0;

	if (!wait_started) {
        fprintf(stderr, "Failed to create VM wait thread.\n");
        status = 1;
    } else {
        workers = malloc(max_clients * sizeof(*workers));
        if (workers != NULL) {
            while (created < max_clients) {
                if (pthread_create(&workers[created], NULL, worker_consumer_thread, &buffer) != 0) {
                    break;
                }
                created++;
            }
        }
		if (created != max_clients) {
            fprintf(stderr, "Failed to start all workers.\n");
            status = 1;
        }
    }
	int register_fd = -1;
	if (status == 0) {
		// Mantém uma ponta de escrita aberta para continuar a aceitar ligações
		// quando o último cliente fecha o FIFO de registo.
		register_fd = open_server_fifo(&dc, register_fifo, O_RDWR);
		if (register_fd == -1) {
			perror("open");
			unlink(register_fifo);
			status = 1;
		}
	}
	while (status == 0) {
        ConnectRequest request;
        int received = read_all(register_fd, &request, sizeof(request));
        if (received != 1) {
            status = received == -1;
            break;
        }
        if (request.opcode != CONNECT) {
            continue;
        }
        pthread_mutex_lock(&buffer.mutex);
		// Espera que termine uma sessão quando todas as vagas estão ocupadas.
        while (buffer.occupied == buffer.capacity) {
            pthread_cond_wait(&buffer.can_produce, &buffer.mutex);
        }

        buffer.requests[buffer.insert_index] = request;
        buffer.insert_index = (buffer.insert_index + 1) % buffer.capacity;
        buffer.count++;
		buffer.occupied++;

        pthread_cond_signal(&buffer.can_consume);
        pthread_mutex_unlock(&buffer.mutex);
    }
	// Fecha a fila e acorda as workers para atenderem os pedidos pendentes antes de sair.
    pthread_mutex_lock(&buffer.mutex);
    buffer.closed = true;
    pthread_cond_broadcast(&buffer.can_consume);
    pthread_mutex_unlock(&buffer.mutex);

    for (size_t i = 0; i < created; i++) {
        pthread_join(workers[i], NULL);
    }
    free(workers);
	free(buffer.requests);
	// Com as workers terminadas, espera que a thread de recolha trate os últimos filhos.
    if (wait_started) {
        pthread_mutex_lock(&dc.mutex);
        dc.shutting_down = 1;
        pthread_cond_signal(&dc.child_cond);
        pthread_mutex_unlock(&dc.mutex);
        pthread_join(wait_thread, NULL);
    }
    if (register_fd != -1) {
        close(register_fd);
    }
    unlink(register_fifo);

    pthread_cond_destroy(&buffer.can_consume);
    pthread_cond_destroy(&buffer.can_produce);
    pthread_mutex_destroy(&buffer.mutex);
    datacenter_destroy(&dc);
    return status;
}