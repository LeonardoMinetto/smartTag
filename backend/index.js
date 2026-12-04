const mqtt = require("mqtt");
const db = require("./firebase");

const BROKER_URL = process.env.MQTT_BROKER_URL;
const MQTT_TOPIC = "smarttag/+/events";

const client = mqtt.connect(BROKER_URL);

client.on("connect", () => {
    console.log("Conectado ao broker MQTT");

    client.subscribe(MQTT_TOPIC, { qos: 1 }, (error) => {
        if (error) {
            console.error("Erro na inscrição:", error.message);
        } else {
            console.log("Inscrito no tópico:", MQTT_TOPIC);
        }
    });
});

client.on("message", async (topic, message) => {
    try {
        const data = JSON.parse(message.toString());

        const deviceId = topic.split("/")[1];

        // Validação básica da mensagem
        if (
            !data ||
            data.impact !== true ||
            !Number.isFinite(data.acceleration_mps2)
        ) {
            console.warn("Evento inválido. Mensagem descartada.");
            return;
        }

        if (!/^[a-zA-Z0-9_-]+$/.test(deviceId)) {
            console.warn("Identificador de dispositivo inválido.");
            return;
        }

        console.log("\nNovo evento recebido");
        console.log("Dispositivo:", deviceId);
        console.log("Impacto:", data.impact);
        console.log("Aceleração:", data.acceleration_mps2, "m/s²");
        console.log("Temperatura interna:", data.temperature_c, "°C");
        console.log("GPS válido:", data.position_valid);

        if (data.gps_available && data.position_valid) {
            console.log("Latitude:", data.latitude_deg);
            console.log("Longitude:", data.longitude_deg);
        }

        const eventId = await saveEvent(deviceId, data);

        console.log("Evento salvo no Firebase!");
        console.log("ID do evento:", eventId);

    } catch (error) {
        console.error("Erro ao processar evento:", error.message);
    }
});


async function saveEvent(deviceId, data) {
    const eventsRef = db.ref(`devices/${deviceId}/events`);

    const eventRef = eventsRef.push();

    await eventRef.set({
        ...data,
        type: "impact",
        received_at: Date.now()
    });

    return eventRef.key;
}