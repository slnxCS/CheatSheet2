#pragma once

#include <stddef.h>

// Storage device: 0 = Flash (LittleFS), 1 = SD Card
void storage_init();
int storage_get();
bool storage_set(int device);
void storage_mount_filesystems();
bool storage_is_available(int device);
bool storage_prepare(int device);

size_t storage_flash_free_bytes();
bool storage_flash_can_write(size_t bytes);
