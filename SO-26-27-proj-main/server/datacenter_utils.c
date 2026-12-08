#include "datacenter_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <pthread.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <math.h>

VMType *VMType_exists(DataCenter *dc, const char* type_id){
	for(size_t i = 0; i < dc->num_vm_types; i++){
		if(strncmp(type_id, dc->vm_types[i].id, MAX_STRING_SIZE) == 0){
			return &dc->vm_types[i];
		}
	}
	return NULL;
}


int reservation_validate(DataCenter *dc, Reservation *reservation) {
    Resources available[dc->num_servers];
    size_t hosted_count[dc->num_servers];
	// Indica quais os servidores cujos dados temporários já foram inicializados.
    int initialized[dc->num_servers];
    memset(initialized, 0, sizeof(initialized));
    size_t vms_count = 0;
    for (size_t i = 0; i < reservation->items_count; i++) {
        ReservationItem *item = &reservation->items[i];
        if (item->amount == 0) {
			pthread_mutex_lock(&dc->output_mutex);
            fprintf(stderr, "Reservation item must request at least one VM.\n");
			pthread_mutex_unlock(&dc->output_mutex);
            return 1;
        }
        VMType *vm_type = item->vm_type;
        size_t server_index = item->server_id - 1;
        if (!initialized[server_index]) {
            available[server_index] = dc->servers[server_index].available;
            hosted_count[server_index] = dc->servers[server_index].num_hosted_vms;
            initialized[server_index] = 1;
        }
        for (size_t j = 0; j < item->amount; j++) {
            if (vms_count >= MAX_RESERVATION_VMS) {
				pthread_mutex_lock(&dc->output_mutex);
                fprintf(stderr, "Reached max of VMS for a reservation.\n");
				pthread_mutex_unlock(&dc->output_mutex);
                return 1;
            }
            if (hosted_count[server_index] >= MAX_HOSTED_VMS) {
				pthread_mutex_lock(&dc->output_mutex);
                fprintf(stderr, "Server \"%zu\" reached the maximum number of hosted VMs.\n", item->server_id);
				pthread_mutex_unlock(&dc->output_mutex);
                return 1;
            }
            if (!resources_can_fit(available[server_index], vm_type->required)) {
				pthread_mutex_lock(&dc->output_mutex);
                fprintf(stderr, "Server \"%zu\" does not have enough resources.\n", item->server_id);
				pthread_mutex_unlock(&dc->output_mutex);
                return 1;
            }
            resources_sub(&available[server_index], vm_type->required);
            hosted_count[server_index]++;
            vms_count++;
        }
    }
    return 0;
}

/**
 * Rolls back the changes made by a reservation operation.
 * 
 * @param reservation Pointer to the reservation being rolled back.
 * @param initial_vms Number of VMs that existed before the operation.
 */
static void reservation_rollback(Reservation *reservation, size_t initial_vms){
	while (reservation->num_vms > initial_vms) {
		VM *vm = reservation->vms[reservation->num_vms - 1];

		Server *server = vm->server;

		// Restore resources
		resources_add(&server->available, vm->type->required);

		// Remove VM from server hosted list
		server->num_hosted_vms--;

		server->hosted_vms[server->num_hosted_vms] = NULL;

		// Remove VM from reservation
		reservation->num_vms--;

		reservation->vms[reservation->num_vms] = NULL;

		free(vm);
	}
}


int reservation_commit(DataCenter *dc, Reservation *reservation){
	// Keep track of how many vms existed before.
	size_t initial_vms = reservation->num_vms;

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		Server *server = &dc->servers[item->server_id - 1];

		for (size_t j = 0; j < item->amount; j++) {
			VM *new_vm = calloc(1, sizeof(VM));
			if (new_vm == NULL) {
				pthread_mutex_lock(&dc->output_mutex);
				fprintf(stderr, "Failed to allocate VM.\n");
				pthread_mutex_unlock(&dc->output_mutex);
				reservation_rollback(reservation, initial_vms);
				return 1;
			}

			snprintf(new_vm->id,
				MAX_VM_ID_STRING,
				"%s_%zu",
				reservation->id,
				reservation->num_vms + 1
			);

			new_vm->type = item->vm_type;
			new_vm->server = server;
			new_vm->state = VM_STATE_RESERVED;

			resources_sub(&server->available, item->vm_type->required);

			server->hosted_vms[server->num_hosted_vms++] = new_vm;
			reservation->vms[reservation->num_vms++] = new_vm;
		}
	}

	reservation->state = RES_STATE_PENDING;

	return 0;
}


Reservation *find_pending_reservation(DataCenter *dc, const char *reservation_id) {
	Reservation *res = NULL;

	for (size_t i = 0; i < dc->num_reservations; i++) {
		if (strcmp(dc->reservations[i].id, reservation_id) == 0) {
			res = &dc->reservations[i];
			break;
		}
	}

	if (!res) {
		pthread_mutex_lock(&dc->output_mutex);
		fprintf(stderr, "Reservation ID %s not found.\n", reservation_id);
		pthread_mutex_unlock(&dc->output_mutex);
		return NULL;
	}

	if (res->state != RES_STATE_PENDING) {
		pthread_mutex_lock(&dc->output_mutex);
		fprintf(stderr, "Reservation ID %s is not in a pending state.\n", reservation_id);
		pthread_mutex_unlock(&dc->output_mutex);
		return NULL;
	}

	return res;
}


void reservation_destroy(DataCenter *dc, Reservation *reservation) {
	// Free every VM belonging to the reservation.
	for (size_t i = 0; i < reservation->num_vms; i++) {
		VM *vm = reservation->vms[i];
		Server *server = vm->server;
		pthread_mutex_lock(&server->mutex);
		// Return the VM resources back to the hosting server.
		resources_add(&server->available, vm->type->required);

		// Remove the VM from the server's hosted VM list.
		for (size_t j = 0; j < server->num_hosted_vms; j++) {
			if (server->hosted_vms[j] == vm) {
				// Shift the remaining VMs one position to the left.
				memmove(&server->hosted_vms[j],
								&server->hosted_vms[j + 1],
								(server->num_hosted_vms - j - 1) * sizeof(VM *));

				server->num_hosted_vms--;
				break;
			}
		}
        pthread_mutex_unlock(&server->mutex);
		free(vm);
		reservation->vms[i] = NULL;
	}
	reservation->num_vms = 0;

	// Find the reservation inside the Data Center reservation list.
	size_t idx;
	for (idx = 0; idx < dc->num_reservations; idx++) {
			if (&dc->reservations[idx] == reservation)
				break;
	}

	// Reservation not found (should never happen).
	if (idx == dc->num_reservations)
		return;

	// Remove the reservation by shifting the remaining ones.
	memmove(&dc->reservations[idx],
					&dc->reservations[idx + 1],
					(dc->num_reservations - idx - 1) * sizeof(Reservation));

	dc->num_reservations--;
}




void *timeout_wait_thread(void *arg){
   Reservation *res = arg;
   sleep(res->timeout_seconds);
   res->timed_out++;
   signal_running_vms(res,SIGTERM);
}


void spawn_vm_child(VM *vm, const char *reservation_id, size_t num_servers, size_t local_cores) {
	char vm_dir[MAX_PATH_SIZE];
	int written = snprintf(vm_dir, sizeof(vm_dir), "/tmp/CloudIST-13/%s/%s", reservation_id, vm->id);
	if (written < 0 || (size_t)written >= sizeof(vm_dir)) {
		_exit(1);
	}
	if (chdir(vm_dir) != 0) {
		perror("chdir");
		_exit(1);
	}
	struct rlimit lim;
	// Obtém a RAM necessária em GB, converte-a para rlim_t e multiplica por 2^30 para obter bytes.
	lim.rlim_cur = (rlim_t)vm->type->required.ram << 30;
	lim.rlim_max = lim.rlim_cur;
	// Tenta limitar a memória virtual do processo
	if (setrlimit(RLIMIT_AS, &lim) != 0) {
		perror("setrlimit");
        _exit(1);
    }
    lim.rlim_cur = (rlim_t)vm->type->required.disk << 30;
    lim.rlim_max = lim.rlim_cur;
	// Tenta limitar o tamanho máximo dos ficheiros escritos pelo processo.
    if (setrlimit(RLIMIT_FSIZE, &lim) != 0) {
        perror("setrlimit");
        _exit(1);
    }
    // Converte a fração de CPU reservada pela VM numa percentagem dos cores locais
	double cpu_percentage = 100.0 * vm->type->required.cpu * (double)local_cores / (vm->server->total.cpu * (double)num_servers);
    long cpu_limit_value = lround(cpu_percentage);
    long max_cpu_limit = 100 * (long)local_cores;
    if (cpu_limit_value < 1) cpu_limit_value = 1;
    if (cpu_limit_value > max_cpu_limit) cpu_limit_value = max_cpu_limit;
    char cpu_limit[MAX_STRING_SIZE];
    snprintf(cpu_limit, sizeof(cpu_limit), "%ld", cpu_limit_value);
    execlp("cpulimit", "cpulimit", "-q", "-f", "-l", cpu_limit, "--", vm->type->exec_path, (char *)NULL);
    perror("execlp");
    _exit(1);
}




// Lança os processos das VMs e inicia a contagem quando todos os forks têm sucesso.
int spawn_all_vms(DataCenter *dc, Reservation *res) {


    for (size_t i = 0; i < res->num_vms; i++) {
		VM *vm = res->vms[i];
		pid_t pid = fork();
        pthread_t timeout_thread;
        res->timed_out = 0;
		if(pthread_create(&timeout_thread,NULL, timeout_wait_thread, &res)==0){
			pthread_detach(timeout_thread);
		}
        if (pid < 0) {
            pthread_mutex_lock(&dc->output_mutex);
			perror("fork");
			pthread_mutex_unlock(&dc->output_mutex);
            return 1;
        }
        if (pid == 0) spawn_vm_child(vm, res->id, dc->num_servers, dc->local_cores);
        vm->pid = pid;
        vm->state = VM_STATE_RUNNING;

        dc->active_children++;
        pthread_cond_signal(&dc->child_cond);
	}
	return 0;

}


/**
 * Returns the VM's reserved resources to the server, removes the VM
 * from both lists, and frees the VM structure.
 *
 * @param res Pointer to the reservation that owns the VM.
 * @param index Position of the finished VM in the reservation.
 */
static void release_finished_vm(Reservation *res, size_t index) {
    VM *vm = res->vms[index];
    Server *server = vm->server;
    pthread_mutex_lock(&server->mutex);
    resources_add(&server->available, vm->type->required);
    for (size_t i = 0; i < server->num_hosted_vms; i++) {
        if (server->hosted_vms[i] == vm) {
            memmove(&server->hosted_vms[i], &server->hosted_vms[i + 1], (server->num_hosted_vms - i - 1) * sizeof(VM *));
            server->num_hosted_vms--;
            server->hosted_vms[server->num_hosted_vms] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&server->mutex);
    memmove(&res->vms[index], &res->vms[index + 1], (res->num_vms - index - 1) * sizeof(VM *));
    res->num_vms--;
    res->vms[res->num_vms] = NULL;
    free(vm);
}


/**
 * Sends a signal to the cpulimit processes still tracked by a reservation.
 *
 * @param res Pointer to the reservation whose processes are signalled.
 * @param sig Signal to send.
 * @return true if at least one signal was sent successfully.
 */
static bool signal_running_vms(Reservation *res, int sig) {
    bool sent = false;
    for (size_t i = 0; i < res->num_vms; i++) {
        if (res->vms[i]->pid > 0 ){
            if(kill(res->vms[i]->pid, sig) == 0)
            sent = true;
        }
    }
    return sent;
}


/**
 * Handles the end of the reservation timeout or the two-second grace period.
 * If the timer fails, terminates the remaining cpulimit processes.
 *
 * @param dc Pointer to the data center.
 * @param res Pointer to the reservation associated with the timer.
 * @param status Wait status of the timer process, set by waitpid().
 */
static void timer_finished(DataCenter *dc, Reservation *res) {
    if (res->timed_out==1){
        res->terminate_client = signal_running_vms(res,SIGTERM);
    }
    if (res->timed_out == 1 && res -> terminate_client) {
        pthread_t timeout_thread;
        res->timeout_seconds=2;
        if(pthread_create(&timeout_thread,NULL, timeout_wait_thread, res)==0){
			pthread_detach(timeout_thread);
		}
    }
    if(res->timed_out == 2 && res -> terminate_client){
        signal_running_vms(res,SIGKILL);
    }
}


/**
 * Handles the exit of a timer or a cpulimit process. When the last cpulimit
 * exits, releases the reservation and notifies the client if it timed out.
 *
 * @param dc Pointer to the data center.
 * @param pid PID of the child process collected by waitpid().
 * @param status Wait status of the child process, set by waitpid().
 */
static void handle_child_exit (DataCenter *dc, pid_t pid, int status) {
    for (size_t i = 0; i < dc->num_reservations; i++) {
        Reservation *res = &dc->reservations[i];
        if(res->timed_out==0){
            continue;
        }
        timer_finished(dc,res);
        for (size_t j = 0; j < res->num_vms; j++) {
            VM *vm = res->vms[j];
			if (vm->pid != pid) continue;
            res->running_vms--;
            if (res->running_vms > 0) {
                release_finished_vm(res, j);
                return;
            }
            
            pid_t owner = 0;
            if (res->timed_out) {
                owner = res->client_pid;
            }
            // O último cpulimit terminou. Envia SIGKILL ao temporizador
            // que ainda estiver registado para o recolher sem esperar pelo prazo.
            reservation_destroy(dc, res);
            if (owner > 1) kill(owner, SIGUSR1);
            return;
        }
    }
}

// Função executada por uma thread responsável por esperar pela terminação
// dos processos filhos das VMs e libertar os respetivos recursos.
void *vm_wait_thread(void *arg) {
    DataCenter *dc = (DataCenter *)arg;
    while (1) {
        pthread_mutex_lock(&dc->mutex);
        // Enquanto não existirem filhos ativos e o programa não estiver a encerrar, a thread fica à espera.
        while (dc->active_children == 0 && !dc->shutting_down) {
			// Adormece a thread, libertando temporariamente o mutex.
            // Quando for acordada, volta a adquirir o mutex antes de continuar a execução.
            pthread_cond_wait(&dc->child_cond, &dc->mutex);
		}
		bool done = dc->shutting_down && dc->active_children == 0;
        pthread_mutex_unlock(&dc->mutex);
        if (done) return NULL;
		int status;
        // Espera pela saída de um filho com os locks libertos, para as workers poderem progredir
        pid_t pid = waitpid(-1, &status, 0);
        if (pid <= 0) continue;
		pthread_rwlock_wrlock(&dc->state_lock);
		pthread_mutex_lock(&dc->mutex);
		dc->active_children--;
		handle_child_exit(dc, pid, status);
		pthread_mutex_unlock(&dc->mutex);
		pthread_rwlock_unlock(&dc->state_lock);
    }
}


const char *vm_state_to_string(VMState state) {
    switch (state) {
        case VM_STATE_RESERVED:   return "RESERVED";
        case VM_STATE_RUNNING:    return "RUNNING";
        case VM_STATE_TERMINATED: return "TERMINATED";
        default:                  return "UNKNOWN";
    }
}


const char *res_state_to_string(ReservationState state) {
    switch (state) {
			case RES_STATE_PENDING:  return "PENDING";
			case RES_STATE_RUNNING:  return "RUNNING";
			case RES_STATE_FINISHED: return "FINISHED";
			default:                 return "UNKNOWN";
    }
}