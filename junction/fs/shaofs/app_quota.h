#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum ShaoFSAppQuotaOp {
    SHAOFS_APP_QUOTA_READ = 0,
    SHAOFS_APP_QUOTA_WRITE = 1,
};

int shaofs_app_quota_wait(pid_t pid, ShaoFSAppQuotaOp op, uint32_t commands, size_t bytes);
