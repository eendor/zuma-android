#ifndef RECOMP_GUEST_THREAD_H
#define RECOMP_GUEST_THREAD_H

#include "x86_state.h"

int recomp_init_thread(Cpu *cpu, uint32_t stack_size, bool main_thread);
void recomp_free_thread(Cpu *cpu);
void recomp_notify_tls(Cpu *cpu, uint32_t reason);

typedef uint32_t (*GuestThreadEntry)(Cpu *cpu, void *arg);
bool recomp_run_thread(Cpu *cpu, GuestThreadEntry entry, void *arg, uint32_t *exit_code);
_Noreturn void recomp_exit_thread(uint32_t code);
_Noreturn void recomp_exit_process(uint32_t code);
void win32_fls_cleanup(Cpu *cpu);

#endif
