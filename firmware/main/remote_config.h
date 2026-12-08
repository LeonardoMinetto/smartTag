
#ifndef REMOTE_CONFIG_H
#define REMOTE_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

// Recupera o limite salvo ou retorna o valor padrão
double RemoteConfig_Load(double f64_default);

// Informa se a task do acelerômetro está disponível
void RemoteConfig_SetReady(bool b_ready);

// Valida, salva e aplica uma configuração recebida
bool RemoteConfig_Process(
    const char *p_c_payload,
    char *p_c_ack,
    size_t sz_ack
);

#endif
