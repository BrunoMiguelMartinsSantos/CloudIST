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


typedef struct ReservationTimer {
    DataCenter *dc; // Data Center that owns the reservation
    unsigned int seconds; // Reservation timeout in seconds
    bool cancelled; // Set to true when waitpid() reports that the last VM has exited
} ReservationTimer;


/**
 * Attempts to send a signal to each VM process with a positive PID
 * in the reservation.
 * 
 * @param res Pointer to the reservation whose processes are signalled.
 * @param sig Signal to send.
 * @return true if at least one signal was sent successfully.
 */
static bool signal_running_vms(Reservation *res, int sig) {
    bool sent = false;
    for (size_t i = 0; i < res->num_vms; i++) {
        pid_t pid = res->vms[i]->pid;
        if (pid > 0 && kill(pid, sig) == 0) {
            sent = true;
        }
    }
    return sent;
}

/**
 * Finds the reservation associated with the given timer.
 *
 * @param dc Pointer to the Data Center containing the reservations.
 * @param timer Pointer to the timer used to identify the reservation.
 * @return Pointer to the matching reservation, or NULL if it is no longer present.
 * @pre The caller holds dc->mutex.
 */
static Reservation *find_timer_reservation(DataCenter *dc, const ReservationTimer *timer) {
    for (size_t i = 0; i < dc->num_reservations; i++) {
        if (dc->reservations[i].timer == timer) 
			return &dc->reservations[i];
    }
    return NULL;
}

/**
 * Checks for cancellation before and after sleeping.
 * Releases the Data Center mutex during the wait.
 *
 * @param timer Pointer to the reservation timer.
 * @param seconds Number of seconds to sleep.
 * @return true if the timer was not cancelled, false otherwise.
 * @pre The caller holds the Data Center mutex.
 * @post The caller holds the Data Center mutex.
 */
static bool sleep_timer_locked(ReservationTimer *timer, unsigned int seconds) {
    // Se a reserva já terminou, salta a espera.
    if (timer->cancelled) {
        return false;
    }
    DataCenter *dc = timer->dc;
    // Liberta o mutex para que a thread de recolha possa cancelar o temporizador.
    pthread_mutex_unlock(&dc->mutex);
    sleep(seconds);
	// Volta a adquirir o mutex antes de consultar a flag de cancelamento.
    pthread_mutex_lock(&dc->mutex);
    return !timer->cancelled;
}

/**
 * Waits for the reservation timeout and sends SIGTERM to its VM processes.
 * Sends SIGKILL to any remaining VM processes after a two-second grace period.
 *
 * @param arg Pointer to the reservation timer owned by this thread.
 * @return NULL when the timer thread finishes.
 */
static void *timeout_wait_thread(void *arg) {
    ReservationTimer *timer = arg;
    DataCenter *dc = timer->dc;
    pthread_mutex_lock(&dc->mutex);
    if (sleep_timer_locked(timer, timer->seconds)) {
        Reservation *res = find_timer_reservation(dc, timer);
         if (res != NULL && signal_running_vms(res, SIGTERM)) {
            res->timed_out = 1;            
			bool two_seconds_passed = sleep_timer_locked(timer, 2);
            res = find_timer_reservation(dc, timer);
            if (two_seconds_passed && res != NULL) {
                signal_running_vms(res, SIGKILL);
            }
        }
        if (res != NULL) res->timer = NULL;
    }
    free(timer);
    dc->active_timers--;
	// Avisa a main para voltar a verificar se ainda há temporizadores ativos
    pthread_cond_signal(&dc->child_cond);
    pthread_mutex_unlock(&dc->mutex);
    return NULL;
}

/**
 * Creates a detached thread to track the reservation timeout.
 * The thread waits for dc->mutex before counting, giving the caller
 * time to finish registering the timer.
 *
 * @param dc Pointer to the Data Center containing the reservation.
 * @param res Pointer to the reservation whose timeout will be tracked.
 * @return 0 on success, or 1 if allocation or thread creation fails.
 * @pre The caller holds dc->mutex.
 */
static int start_timer(DataCenter *dc, Reservation *res) {
    ReservationTimer *timer = malloc(sizeof(*timer));
    if (timer == NULL) return 1;
    timer->dc = dc;
    timer->seconds = res->timeout_seconds;
    timer->cancelled = false;
    pthread_t thread;
    if (pthread_create(&thread, NULL, timeout_wait_thread, timer) != 0) {
        free(timer);
        return 1;
    }
	// Liberta automaticamente os recursos da thread quando ela termina, sem pthread_join()
    pthread_detach(thread);
    res->timer = timer;
    dc->active_timers++;
    return 0;
}


void spawn_vm_child(VM *vm, const char *reservation_id) {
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
    const char *exec_path = vm->type->exec_path;
	execlp(exec_path, exec_path, (char *)NULL);
    perror("execlp");
    _exit(1);
}


// Lança os processos das VMs e inicia a contagem quando todos os forks têm sucesso.
int spawn_all_vms(DataCenter *dc, Reservation *res) {
	size_t i;
	for (i = 0; i < res->num_vms; i++) {
		VM *vm = res->vms[i];
		pid_t pid = fork();
        if (pid < 0) break;
		if (pid == 0) spawn_vm_child(vm, res->id);
        vm->pid = pid;
        vm->state = VM_STATE_RUNNING;
		res->running_vms++;
        dc->active_children++;
	}
	// Avisa a thread de recolha se foi criado pelo menos um processo filho.
	if (res->running_vms > 0) pthread_cond_signal(&dc->child_cond);
	// Só inicia o temporizador depois de todos os fork() terem sucesso.
	if (i == res->num_vms && start_timer(dc, res) == 0) return 0;
	// Se o arranque falhar, termina os filhos que chegaram a ser criados.
	signal_running_vms(res, SIGKILL);
	return 1;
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
 * Updates the reservation after waitpid() collects a VM process.
 * Releases the VM's resources. If it was the last VM, cancels any active
 * timer, removes the reservation, and sends SIGUSR1 to the client if
 * the reservation timed out and the client is still connected.
 *
 * @param dc Pointer to the Data Center containing the reservations.
 * @param pid PID of the VM process collected by waitpid().
 * @pre The caller holds dc->mutex and the write lock on dc->state_lock.
 */
static void handle_child_exit (DataCenter *dc, pid_t pid) {
    for (size_t i = 0; i < dc->num_reservations; i++) {
        Reservation *res = &dc->reservations[i];
        for (size_t j = 0; j < res->num_vms; j++) {
			if (res->vms[j]->pid != pid) continue;
            res->running_vms--;
            if (res->running_vms > 0) {
                release_finished_vm(res, j);
                return;
            }
			// A última VM terminou. Cancela o temporizador se ainda estiver ativo.
			if (res->timer != NULL) res->timer->cancelled = true;
			// Se a reserva expirou, guarda o PID do cliente antes de a remover.
			pid_t owner = 0;
			if (res->timed_out) {
    			owner = res->client_pid;
			}
            reservation_destroy(dc, res);
			// O valor 0 indica que não há cliente a avisar. O PID 1 pertence ao init.
            if (owner > 1) kill(owner, SIGUSR1);
            return;
        }
    }
}

/**
 * Waits for VM processes to exit, collects them, and updates their reservations.
 *
 * @param arg Pointer to the Data Center shared by the server threads.
 * @return NULL after all children are collected during shutdown, or if waitpid() fails.
 */
void *vm_wait_thread(void *arg) {
    DataCenter *dc = arg;
    while (1) {
		// Espera até haver filhos para recolher ou o servidor encerrar.
        pthread_mutex_lock(&dc->mutex);
        while (dc->active_children == 0 && !dc->shutting_down) {
            pthread_cond_wait(&dc->child_cond, &dc->mutex);
		}
		// Durante o encerramento, só termina depois de recolher todos os filhos.
		bool done = dc->shutting_down && dc->active_children == 0;
        pthread_mutex_unlock(&dc->mutex);
        if (done) return NULL;
		// Espera pela saída de qualquer filho com os locks libertos.
		pid_t pid = waitpid(-1, NULL, 0);
		if (pid == -1) {
			perror("waitpid");
			return NULL;
		}
		pthread_rwlock_wrlock(&dc->state_lock);
		pthread_mutex_lock(&dc->mutex);
		dc->active_children--;
		handle_child_exit(dc, pid);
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