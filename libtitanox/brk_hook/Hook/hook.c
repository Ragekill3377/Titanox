// Modified by Euclid Jan G.
/* Original owner: Saagar Jha */
//
// iOS 26 / macOS 26 compatibility:
//   On 26+ the kernel pins and guards thread control ports, so
//   thread_set_state(thread, ARM_DEBUG_STATE64) raises a fatal EXC_GUARD
//   (GUARD_TYPE_MACH_PORT, violation THREAD_SET_STATE) — this used to SIGKILL
//   the host process the moment hook() ran. See frida/frida#3757.
//
//   task_set_state(mach_task_self(), ARM_DEBUG_STATE64) is NOT guarded, and the
//   debug state it installs is inherited by every thread created afterwards, so
//   hooks placed on code that runs on such threads still fire. We therefore:
//     * arm the task-level debug state on all OS versions, and
//     * only fall back to the per-thread loop on pre-26 systems (there it is
//       needed to arm already-existing threads, e.g. the main thread).
//   Limitation on 26+: functions that only ever run on a pre-existing thread
//   (such as the main thread) cannot be trapped, because that thread's debug
//   registers can no longer be written in-process.
//
//   The exception port is registered with a secure behavior
//   (EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES) and the MIG callbacks no
//   longer abort() on an unrelated exception (they return KERN_FAILURE).

#include "hook.h"
#include "mach_excServer.h"
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach-o/dyld_images.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

mach_port_t server;
static mach_port_t orig_handler_port = MACH_PORT_NULL; // for debuggers

struct hook {
    uintptr_t old;
    uintptr_t new;
};
static struct hook hooks[16];
static int active_hooks;

// Returns true on 26+, where in-process thread_set_state is guarded.
static bool thread_set_state_is_guarded(void) {
    if (__builtin_available(iOS 26.0, macOS 26.0, tvOS 26.0, watchOS 26.0, visionOS 26.0, *))
        return true;
    return false;
}

// Redirect PC to the replacement if the trapping PC is one of our hooks.
static kern_return_t redirect(arm_thread_state64_t *old, arm_thread_state64_t *new,
                              mach_msg_type_number_t old_cnt, mach_msg_type_number_t *new_cnt) {
    for (int i = 0; i < active_hooks; ++i) {
        if (hooks[i].old == arm_thread_state64_get_pc(*old)) {
            *new = *old;
            *new_cnt = old_cnt;
            arm_thread_state64_set_pc_fptr(*new, (void *)hooks[i].new);
            return KERN_SUCCESS;
        }
    }
    return KERN_FAILURE;
}

kern_return_t catch_mach_exception_raise(
    mach_port_t exception_port,
    mach_port_t thread,
    mach_port_t task,
    exception_type_t exception,
    mach_exception_data_t code,
    mach_msg_type_number_t codeCnt) {
    return KERN_FAILURE; // only called if not hooked
}

kern_return_t catch_mach_exception_raise_state(
    mach_port_t exception_port,
    exception_type_t exception,
    const mach_exception_data_t code,
    mach_msg_type_number_t codeCnt,
    int *flavor,
    const thread_state_t old_state,
    mach_msg_type_number_t old_stateCnt,
    thread_state_t new_state,
    mach_msg_type_number_t *new_stateCnt) {

    kern_return_t kr = redirect((arm_thread_state64_t *)old_state, (arm_thread_state64_t *)new_state,
                                old_stateCnt, new_stateCnt);
    if (kr == KERN_SUCCESS) return kr;

    // forward to the debugger's handler, if any
    if (orig_handler_port != MACH_PORT_NULL) {
        return mach_msg_server(mach_exc_server, sizeof(union __RequestUnion__catch_mach_exc_subsystem), orig_handler_port, MACH_MSG_OPTION_NONE);
    }
    return KERN_FAILURE;
}

// Secure behavior: EXCEPTION_STATE_IDENTITY carries thread/task identity send
// rights alongside the state; we only need the state to redirect PC.
kern_return_t catch_mach_exception_raise_state_identity(
    mach_port_t exception_port,
    mach_port_t thread,
    mach_port_t task,
    exception_type_t exception,
    mach_exception_data_t code,
    mach_msg_type_number_t codeCnt,
    int *flavor,
    thread_state_t old_state,
    mach_msg_type_number_t old_stateCnt,
    thread_state_t new_state,
    mach_msg_type_number_t *new_stateCnt) {

    kern_return_t kr = redirect((arm_thread_state64_t *)old_state, (arm_thread_state64_t *)new_state,
                                old_stateCnt, new_stateCnt);
    if (thread != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), thread);
    if (task != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), task);
    return kr;
}

// custom exception handler which tells the cpu to redirect execution
void *exception_handler(void *unused) {
    while (1) {
        mach_msg_server(mach_exc_server, sizeof(union __RequestUnion__catch_mach_exc_subsystem), server, MACH_MSG_OPTION_NONE);
    }
    return NULL;
}

// Apply the current debug state. task-level everywhere; per-thread only on
// pre-26 systems (where it is safe and needed to arm existing threads).
static bool apply_debug_state(arm_debug_state64_t *state) {
    if (task_set_state(mach_task_self(), ARM_DEBUG_STATE64, (thread_state_t)state, ARM_DEBUG_STATE64_COUNT) != KERN_SUCCESS)
        return false;

    if (thread_set_state_is_guarded())
        return true; // 26+: task-level only, never touch thread ports

    thread_act_array_t threads;
    mach_msg_type_number_t thread_count = 0;
    if (task_threads(mach_task_self(), &threads, &thread_count) != KERN_SUCCESS)
        return true;

    bool success = true;
    for (mach_msg_type_number_t i = 0; i < thread_count; ++i) {
        if (thread_set_state(threads[i], ARM_DEBUG_STATE64, (thread_state_t)state, ARM_DEBUG_STATE64_COUNT) != KERN_SUCCESS)
            success = false;
    }
    for (mach_msg_type_number_t i = 0; i < thread_count; ++i)
        mach_port_deallocate(mach_task_self(), threads[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)threads, thread_count * sizeof(*threads));
    return success;
}

// Rebuild the debug state from the live hook table.
static void build_debug_state(arm_debug_state64_t *state) {
    arm_debug_state64_t s = {};
    for (int i = 0; i < active_hooks && i < 6; ++i) {
        s.__bvr[i] = hooks[i].old;
        s.__bcr[i] = 0x1e5; // E=1, PMC=EL0, BAS=0xf
    }
    *state = s;
}

bool hook(void *old[], void *new[], int count) {
    if (count > 6) return false; // max 6 HW breakpoint slots

    static bool initialized;
    static int breakpoints;

    if (!initialized) {
        size_t size = sizeof(breakpoints);
        sysctlbyname("hw.optional.breakpoint", &breakpoints, &size, NULL, 0); // usually 6

        // save existing exception port (LLDB's/debugger's)
        mach_port_t current_ports[EXC_TYPES_COUNT];
        mach_msg_type_number_t port_count = EXC_TYPES_COUNT;
        exception_mask_t masks[EXC_TYPES_COUNT];
        exception_behavior_t behaviors[EXC_TYPES_COUNT];
        thread_state_flavor_t flavors[EXC_TYPES_COUNT];
        if (task_get_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, masks, &port_count, current_ports, behaviors, flavors) == KERN_SUCCESS) {
            if (port_count > 0) orig_handler_port = current_ports[0];
        }

        // alloc a new exception port with a SECURE behavior
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &server);
        mach_port_insert_right(mach_task_self(), server, server, MACH_MSG_TYPE_MAKE_SEND);
        task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT, server, EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES, ARM_THREAD_STATE64);

        pthread_t thread;
        pthread_create(&thread, NULL, exception_handler, NULL);

        initialized = true;
    }

    if (breakpoints > 0 && count > breakpoints) return false;

    for (int i = 0; i < count; i++) {
        if (active_hooks >= 6) return false;
        hooks[active_hooks] = (struct hook){(uintptr_t)old[i], (uintptr_t)new[i]};
        active_hooks++;
    }

    arm_debug_state64_t state;
    build_debug_state(&state);
    return apply_debug_state(&state);
}

bool unhook(void *old[], int count) {
    for (int i = 0; i < count; i++) {
        for (int j = 0; j < active_hooks; j++) {
            if (hooks[j].old == (uintptr_t)old[i]) {
                hooks[j] = hooks[active_hooks - 1]; // move last hook into this slot
                active_hooks--;
                break;
            }
        }
    }

    arm_debug_state64_t state;
    build_debug_state(&state);
    return apply_debug_state(&state);
}
