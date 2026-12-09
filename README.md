# SmartTag — primeira versão

Esta versão contém uma seção de telemetria e um histórico de ocorrências para simular como seria o funcionamento real da tag.

## Dados apresentados

- nível da bateria;
- intensidade do sinal;
- temperatura interna;
- quantidade de mensagens recebidas na sessão;
- horário da última atualização;
- pico de impacto e aceleração resultante coletados pelo acelerômetro;
- inclinação e velocidade angular coletadas pelo giroscópio;
- ocorrências de bateria baixa, sinal fraco, temperatura, impacto ou orientação fora da faixa esperada.

Os valores são simulados localmente no arquivo `smartTag.js`. A cada cinco segundos são aplicadas variações nos sensores, a bateria diminui lentamente e o contador de mensagens aumenta.

## Parâmetros monitorados

- bateria: mínimo de 20%;
- sinal: mínimo de −80 dBm;
- temperatura: entre 18 °C e 28 °C;
- impacto: máximo de 3 g;
- inclinação: máximo de 30°.

O acelerômetro fornece o pico de impacto e a aceleração resultante da carga. O giroscópio registra a inclinação e a velocidade angular para identificar uma orientação incorreta do produto.

Uma ocorrência é adicionada ao histórico quando uma leitura ultrapassa um desses limites. Um novo registro do mesmo tipo só é criado depois que a leitura volta ao normal e sai novamente do parâmetro.

## Executar localmente
Execute o comando `python3 -m http.server 8000`.

Acesse `http://localhost:8000`.

## 3. Hardware

### Materiais

| Material | Quantidade / observação |
|---|---:|
| Placa de fenolite com módulo ESP32-WROOM soldado diretamente | 1 |
| MPU-6050 em módulo GY-521 | 1 |
| GPS GY-GPSV3 com NEO-M8N | 1 |
| Bateria 18650, 3,7 V, 6800 mAh | 1 |
| Módulo carregador TP4056 com proteção, Micro USB | 1 |
| Regulador TPS63802 | 1 |
| Case impressa em 3D, projetada no SolidWorks | 1, aproximadamente 11 × 9 × 3 cm |
| Papel fotográfico | 4 folhas usadas nas tentativas; cerca de 1/6 de folha na placa final |
| Solução de corrosão | Usada em cerca de 6 tentativas; volume não informado |
| Solda e filamento de impressão | Quantidade não informada |

### 3.1 Montagem do protótipo

1. Imprimir o layout do circuito em papel fotográfico.
2. Transferir o desenho para a placa de fenolite usando um ferro de passar.
3. Corroer a placa.
4. Soldar os componentes na placa.
5. Acomodar o circuito na case projetada no SolidWorks e impressa em 3D.

### 3.2 Conexões elétricas

As conexões abaixo seguem os GPIOs configurados no firmware.

| Origem | Destino | Sinal |
|---|---|---|
| MPU-6050 GY-521 SDA | ESP32 GPIO25 | I²C SDA |
| MPU-6050 GY-521 SCL | ESP32 GPIO26 | I²C SCL |
| GPS GY-GPSV3 TX | ESP32 GPIO16 | UART2 RX |
| ESP32 GPIO17 | GPS GY-GPSV3 RX | UART2 TX |
| Saída 3,3 V do TPS63802 | ESP32, MPU-6050 e GPS | Alimentação |
| GND da alimentação e dos módulos | Todos os módulos | Terra comum |

A alimentação parte da bateria 18650, passa pelo TP4056 e segue para o TPS63802, ajustado para fornecer 3,3 V às placas e módulos.

**Esquema elétrico:** adicionar `docs/imagens/esquema_eletrico.png`.

![Esquema elétrico](docs/imagens/esquema_eletrico.png)

### 3.3 Protótipo montado

Adicionar a fotografia em `docs/imagens/prototipo.jpg`.

![Protótipo SmartTag](docs/imagens/prototipo.jpg)
