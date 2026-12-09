# Arquitetura

O ESP32 lê o MPU-6050 por I²C e o GPS NEO-M8N por UART. Publica eventos de impacto e posições pelo MQTT no broker Mosquitto. O backend Node.js valida as mensagens e grava os dados no Firebase Realtime Database; o dashboard consulta o Firebase.

```text
MPU-6050 ── I²C ──┐
                  ├── ESP32 ── MQTT ── Mosquitto ── backend ── Firebase ── dashboard
NEO-M8N ── UART ──┘                         ▲             │
                                           └── configuração ┘
```

## Conexões definidas no firmware

- MPU-6050: SDA no GPIO25 e SCL no GPIO26.
- GPS: UART2 a 9600 baud, ESP32 RX no GPIO16 e TX no GPIO17.
- Limiar de impacto padrão: 35 m/s²; configurações remotas aceitas entre 10 e 100 m/s² e salvas na NVS.
- Envio periódico de posição GPS: a cada 10 minutos.

## Fluxo MQTT e armazenamento

| Tópico | Direção | Dados |
|---|---|---|
| `smarttag/ST-042/events` | ESP32 → backend | Evento de impacto |
| `smarttag/ST-042/location` | ESP32 → backend | Posição GPS |
| `smarttag/ST-042/config` | backend → ESP32 | Configuração remota |
| `smarttag/ST-042/config/ack` | ESP32 → backend | Confirmação da configuração |

O backend armazena eventos e localizações em `devices/<id>/events` e `devices/<id>/locations`, mantém `last_location` e registra as configurações desejada (`config/desired`) e aplicada (`config/reported`) em `devices/ST-042`.

O dashboard oferece histórico de impactos, mapa, gráficos e configuração remota. O fluxo de configuração é: dashboard grava `desired` no Firebase; backend publica no MQTT; ESP32 aplica e confirma; backend grava `reported`.