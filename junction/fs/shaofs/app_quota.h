#pragma once

#include <stddef.h>
#include <sys/types.h>

int shaofs_app_quota_wait(pid_t pid, size_t bytes);
void shaofs_app_quota_on_proc_exit(pid_t pid);
