# SmartTag

**Sistema IoT para monitoramento de localização e eventos de impacto em cargas.**

A SmartTag é um protótipo de Internet das Coisas (IoT) desenvolvido para acompanhar cargas durante o transporte, permitindo monitorar sua localização geográfica e identificar eventos de impacto. O sistema integra sensores físicos, processamento embarcado, comunicação MQTT, armazenamento em nuvem e uma aplicação web para consulta das informações.

## 1. Objetivo do projeto

O objetivo da SmartTag é desenvolver um dispositivo capaz de monitorar as condições de movimentação de uma carga e disponibilizar informações relevantes para seu acompanhamento.

O ESP32 realiza a aquisição dos dados dos sensores e o processamento local das leituras. Quando identifica um evento de impacto que ultrapassa o parâmetro estabelecido, o dispositivo registra a ocorrência e a encaminha à plataforma. As informações de localização também são transmitidas periodicamente.

A aplicação web permite consultar os registros, visualizar a posição geográfica da tag e analisar o histórico de ocorrências.

## 2. Arquitetura do sistema

A arquitetura da SmartTag está organizada em quatro camadas:

1. **Dispositivos:** aquisição de dados pelo MPU-6050 e NEO-M8N, controlada pelo ESP32.
2. **Conectividade:** comunicação Wi-Fi e troca de mensagens pelo protocolo MQTT, utilizando Eclipse Mosquitto.
3. **Plataforma:** processamento das mensagens pelo backend Node.js e persistência no Firebase Realtime Database.
4. **Aplicação:** dashboard web para visualização dos dados, localização, impactos e estatísticas.

### Fluxo de funcionamento

O fluxo principal começa nos sensores, passa pelo firmware e pelo broker MQTT e chega ao backend, que valida e armazena os registros no Firebase. A aplicação web consulta o banco de dados e apresenta as informações ao usuário.

O sistema também possui comunicação no sentido inverso para configuração remota do dispositivo, permitindo enviar parâmetros de funcionamento pela plataforma.

## 3. Componentes e tecnologias

### Hardware

| Componente | Função |
|---|---|
| ESP32 | Microcontrolador responsável pelo processamento e comunicação |
| MPU-6050 | Acelerômetro e giroscópio para identificação de movimentos e impactos |
| NEO-M8N | Módulo GPS para obtenção da localização geográfica |

### Software

| Tecnologia | Aplicação |
|---|---|
| ESP-IDF | Desenvolvimento do firmware |
| FreeRTOS | Gerenciamento das tarefas embarcadas |
| MQTT | Comunicação entre os dispositivos e a plataforma |
| Eclipse Mosquitto | Broker MQTT |
| Node.js | Processamento e validação das mensagens |
| Firebase Realtime Database | Armazenamento dos registros |
| Firebase Authentication | Autenticação dos usuários |
| HTML, CSS e JavaScript | Desenvolvimento da interface web |
| Leaflet | Visualização cartográfica |
| Chart.js | Construção dos gráficos |
| Cloudflare | Hospedagem e disponibilização da aplicação web |
| Docker Compose | Inicialização do broker MQTT |

## 4. Estrutura do repositório

```text
smartTag/
├── backend/
│   ├── index.js
│   ├── firebase.js
│   ├── package.json
│   └── .env.example
│
├── firmware/
│   ├── main/
│   │   ├── main.c
│   │   ├── mpu6050_impact.c
│   │   ├── mpu6050_impact.h
│   │   ├── gps_neo_m8n.c
│   │   ├── gps_neo_m8n.h
│   │   ├── mqtt_telemetry.c
│   │   └── mqtt_telemetry.h
│   ├── CMakeLists.txt
│   └── sdkconfig
│
├── frontend/
│   ├── index.html
│   ├── smartTag.js
│   ├── map.js
│   ├── charts.js
│   ├── historyFilters.js
│   ├── firebase.js
│   └── styles.css
│
├── mosquitto/
│   └── config/
│       └── mosquitto.conf
│
├── docker-compose.yml
└── README.md
```

## 5. Funcionamento das camadas

### 5.1 Firmware

O firmware é desenvolvido em C utilizando ESP-IDF.

Suas principais responsabilidades são:

- Inicializar e conectar o ESP32 à rede Wi-Fi.
- Realizar a comunicação I²C com o MPU-6050.
- Adquirir e processar os dados de aceleração e rotação.
- Identificar eventos de impacto com base em um limiar configurado.
- Realizar a comunicação UART com o GPS NEO-M8N.
- Publicar informações de localização periodicamente.
- Transmitir eventos de impacto pelo MQTT.
- Manter registros pendentes de impacto na memória não volátil (NVS), permitindo novas tentativas de envio quando necessário.

O firmware utiliza tarefas do FreeRTOS para separar a aquisição dos sensores, a leitura do GPS e a comunicação MQTT.

**Parâmetros atualmente definidos no código:**

| Parâmetro | Configuração |
|---|---|
| Período de amostragem do MPU-6050 | 5 ms |
| Limiar de impacto | 5,0 m/s² |
| Intervalo de publicação do GPS | 10 minutos |
| Comunicação I²C | GPIO 25 (SDA) e GPIO 26 (SCL) |
| Comunicação UART do GPS | GPIO 16 (RX) e GPIO 17 (TX) |

### 5.2 Conectividade MQTT

O Eclipse Mosquitto atua como intermediário entre os dispositivos e o backend.

Os tópicos utilizados pelo firmware são:

| Tópico | Informação |
|---|---|
| `smarttag/ST-042/events` | Eventos de impacto |
| `smarttag/ST-042/location` | Informações de localização |

As mensagens são transmitidas em formato JSON.

O firmware utiliza QoS 2 para publicação, com confirmação de entrega pelo protocolo MQTT.

O broker está configurado para utilizar a porta 1883. A configuração atual permite conexões anônimas e não utiliza TLS, sendo adequada apenas ao ambiente de testes controlado do protótipo.

### 5.3 Backend e armazenamento

O backend utiliza Node.js e a biblioteca MQTT para estabelecer conexão com o broker e receber as mensagens publicadas pelo dispositivo.

As mensagens são validadas antes de serem armazenadas no Firebase Realtime Database.

A organização dos registros segue a estrutura:

```text
devices/
└── ST-042/
    ├── events/
    │   └── event_id/
    │       ├── impact
    │       ├── acceleration_mps2
    │       ├── temperature_c
    │       └── received_at
    │
    ├── locations/
    │   └── location_id/
    │       ├── latitude_deg
    │       ├── longitude_deg
    │       ├── altitude_m
    │       ├── speed_kmh
    │       └── received_at
    │
    └── last_location/
```

Os identificadores dos eventos são gerados pelo Firebase. O campo `received_at` registra o horário de recebimento da mensagem pelo backend.

### 5.4 Aplicação web

O dashboard permite acompanhar as informações armazenadas no Firebase.

As funcionalidades implementadas incluem:

- Consulta dos eventos de impacto.
- Visualização da localização geográfica em mapa interativo.
- Representação do trajeto registrado.
- Exibição dos impactos associados às coordenadas disponíveis.
- Consulta do histórico de ocorrências.
- Filtros por intervalo de datas.
- Gráficos de intensidade e frequência dos impactos.
- Cálculo de impacto máximo e médio.
- Autenticação de usuários.
- Sincronização das informações com o Firebase.

A aplicação está publicada na plataforma Cloudflare.

## 6. Configuração e execução

### 6.1 Pré-requisitos

Para executar os serviços localmente, são necessários:

- Docker e Docker Compose.
- Node.js.
- ESP-IDF configurado para ESP32.
- Python 3, para servir a aplicação web localmente.
- Projeto Firebase configurado.
- Credenciais de acesso ao Firebase.

### 6.2 Inicialização do broker MQTT

Na raiz do repositório, execute:

```bash
docker compose up -d
```

Para verificar se o container está em execução:

```bash
docker compose ps
```

O broker ficará disponível na porta 1883 do computador hospedeiro.

### 6.3 Configuração e execução do backend

Entre na pasta do backend:

```bash
cd backend
```

Instale as dependências:

```bash
npm install
```

Crie o arquivo de configuração:

```bash
cp .env.example .env
```

Configure as variáveis de ambiente:

```env
MQTT_BROKER_URL=mqtt://127.0.0.1:1883
FIREBASE_DATABASE_URL=https://SEU-PROJETO-default-rtdb.firebaseio.com
GOOGLE_APPLICATION_CREDENTIALS=/caminho/para/service-account.json
```

O arquivo JSON deve corresponder a uma conta de serviço com as permissões necessárias para acessar o Firebase Realtime Database.

Inicie o backend:

```bash
node --env-file=.env index.js
```

O terminal deverá indicar a conexão com o broker e a inscrição nos tópicos de telemetria.

### 6.4 Compilação e gravação do firmware

Configure o ambiente ESP-IDF e entre na pasta do firmware:

```bash
cd firmware
```

Configure o alvo:

```bash
idf.py set-target esp32
```

Antes da compilação, configure localmente os parâmetros de conexão Wi-Fi, as credenciais necessárias e o endereço do broker MQTT. Não publique credenciais pessoais ou institucionais no repositório.

Compile o projeto:

```bash
idf.py build
```

Grave o firmware na placa:

```bash
idf.py -p /dev/ttyUSB0 flash monitor
```

Substitua `/dev/ttyUSB0` pela porta serial identificada no computador.

### 6.5 Execução local do dashboard

Na raiz do repositório, execute:

```bash
python3 -m http.server 8000 --directory frontend
```

Acesse pelo navegador:

```text
http://localhost:8000
```

A autenticação e o acesso ao banco dependem das configurações do projeto Firebase.

## 7. Testes e validação

Foram realizados testes funcionais básicos durante o desenvolvimento, verificando a comunicação entre os componentes e a apresentação das informações na aplicação.

Os principais pontos de verificação são:

- Aquisição de dados pelo MPU-6050.
- Recepção de coordenadas pelo GPS NEO-M8N.
- Identificação de eventos de impacto.
- Publicação das mensagens nos tópicos MQTT.
- Recebimento e validação das mensagens pelo backend.
- Persistência dos registros no Firebase.
- Atualização das informações no dashboard.
- Aplicação dos filtros de histórico.
- Comunicação de configuração remota.

É necessário distinguir os dados adquiridos pelos sensores físicos dos registros simulados utilizados nos testes da aplicação. Os registros de teste via MQTT não devem ser apresentados como medições físicas.

A validação de precisão, latência, perdas de mensagens e autonomia energética ainda depende de ensaios experimentais sistemáticos.

## 8. Limitações e trabalhos futuros

O protótipo ainda apresenta limitações que devem ser consideradas em uma eventual aplicação logística.

Entre os trabalhos futuros estão:

- Realização de testes prolongados em condições reais de transporte.
- Avaliação da precisão do posicionamento GPS.
- Avaliação da sensibilidade e dos limiares de detecção de impacto.
- Análise do consumo energético e da autonomia da bateria.
- Aprimoramento do circuito de alimentação.
- Redução das dimensões físicas do dispositivo.
- Implementação de comunicação móvel para operações fora de áreas com Wi-Fi.
- Aprimoramento da segurança da comunicação MQTT.
- Ampliação dos mecanismos de recuperação e monitoramento de falhas.

## 9. Evidências do desenvolvimento

As evidências do funcionamento devem acompanhar a documentação do projeto, incluindo:

- Fotografias do protótipo e dos componentes eletrônicos.
- Registros do terminal durante a execução do firmware.
- Mensagens recebidas pelo broker MQTT.
- Registros armazenados no Firebase.
- Capturas de tela das funcionalidades do dashboard.
- Demonstração dos filtros de histórico e da configuração remota.
- Vídeo demonstrativo do funcionamento integrado.

## 10. Gerenciamento do projeto

O desenvolvimento é organizado por meio do GitHub, utilizando versionamento do código e organização das atividades em tarefas.

O repositório centraliza os componentes de firmware, backend, frontend e configuração do broker, permitindo acompanhar a evolução das implementações e registrar alterações.

As atividades e pendências devem ser documentadas por meio de Issues e do quadro de gerenciamento utilizado pela equipe.

## 11. Equipe

Projeto desenvolvido como atividade acadêmica da disciplina de Internet das Coisas (IoT), da Universidade Tecnológica Federal do Paraná (UTFPR), Campus Pato Branco.

**Repositório:** [github.com/LeonardoMinetto/smartTag](https://github.com/LeonardoMinetto/smartTag)

**Aplicação:** Dashboard web da SmartTag, publicada na plataforma Cloudflare.
