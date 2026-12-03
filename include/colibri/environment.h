#ifndef COLIBRI_RUNTIME_ENVIRONMENT_H
#define COLIBRI_RUNTIME_ENVIRONMENT_H

#define ENV_FILE_PATH        "/carrier/environment.txt"
#define ENV_MAX_SIZE 512


typedef void (*env_callback_t)(char *, size_t length, void*);

#include <stdbool.h>
#include <stddef.h>

/* Reads ENV_FILE_PATH. A missing file is not an error: the environment is
 * then empty and environment_available() is false. */
int environment_initialize();
/* True once environment_initialize() has read an environment file. */
bool environment_available(void);
void environment_path_read(char *env_variable, env_callback_t callback, void* user_data );

#endif //COLIBRI_RUNTIME_ENVIRONMENT_H
