#pragma once

// True while patcher ASI plugins that didn't match during a static load are waiting for the exe to unpack
bool HasPendingPatchers();

// Retries pending patcher ASI plugins if the exe's executable sections have changed since static load
void RetryPendingPatchers();
