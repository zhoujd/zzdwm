#include "state.h"

volatile sig_atomic_t interrupted;
int esc_interrupted;
volatile sig_atomic_t agent_exit_status;
int one_shot;
int ui_mode;
bool full_access; /* Always default to secure mode */
