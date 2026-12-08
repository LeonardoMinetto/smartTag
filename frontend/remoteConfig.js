import { db, auth } from "./firebase.js";

import {
    ref,
    set,
    onValue
} from "https://www.gstatic.com/firebasejs/13.3.0/firebase-database.js";

import {
    onAuthStateChanged
} from "https://www.gstatic.com/firebasejs/13.3.0/firebase-auth.js";

const DEVICE_ID = "ST-042";

const GRAVITY = 9.80665;

const MIN_THRESHOLD = 10;
const MAX_THRESHOLD = 100;

const CONFIG_PATH =
    `devices/${DEVICE_ID}/config`;

let unsubscribeConfig = null;

let currentConfig = {};

let configLoaded = false;

let saving = false;

let sessionVersion = 0;

const configElements = {

    form: document.querySelector("#remoteConfigForm"),

    input: document.querySelector("#impactThreshold"),

    conversion: document.querySelector("#thresholdConversion"),

    desired: document.querySelector("#desiredThreshold"),

    reported: document.querySelector("#reportedThreshold"),

    status: document.querySelector("#configStatus"),

    feedback: document.querySelector("#configFeedback"),

    lastUpdate: document.querySelector("#configLastUpdate"),

    saveButton: document.querySelector("#saveConfigButton")
};

function isValidThreshold(value) {

    return (
        Number.isFinite(value) &&
        value >= MIN_THRESHOLD &&
        value <= MAX_THRESHOLD
    );
}

function formatThreshold(value) {

    if (!isValidThreshold(value)) {
        return "--";
    }

    return `${value.toFixed(1)} m/s²`;
}

function updateConversion() {

    const value = configElements.input.valueAsNumber;

    if (!isValidThreshold(value)) {

        configElements.conversion.textContent =
            "Equivalente em g: --";

        return;
    }

    const valueG = value / GRAVITY;

    configElements.conversion.textContent =
        `Equivalente em g: ${valueG.toFixed(2)} g`;
}

function setConfigStatus(message, type = "") {

    configElements.status.textContent = message;

    configElements.status.className = type;
}


function renderConfig(config) {

    const desired = config?.desired;

    const reported = config?.reported;

    configElements.desired.textContent =
        formatThreshold(desired?.impact_threshold_mps2);

    configElements.reported.textContent =
        reported?.status === "applied"
            ? formatThreshold(reported.impact_threshold_mps2)
            : "--";

    const receivedAt = reported?.received_at;

    if (
        reported?.status === "applied" &&
        Number.isFinite(receivedAt) &&
        Number.isFinite(new Date(receivedAt).getTime())
    ) {

        configElements.lastUpdate.textContent =
            "Última confirmação: " +
            new Date(receivedAt).toLocaleString("pt-BR");

    } else {

        configElements.lastUpdate.textContent =
            "Última confirmação: --";
    }

    if (saving) {

        setConfigStatus(
            "Gravando solicitação no Firebase...",
            "pending"
        );

        return;
    }

    if (!desired) {

        setConfigStatus(
            "Nenhuma configuração solicitada"
        );

        return;
    }

    const synchronized =

        reported?.status === "applied" &&

        reported.version === desired.version &&

        reported.impact_threshold_mps2 ===
            desired.impact_threshold_mps2;

    if (synchronized) {

        setConfigStatus(
            "Configuração sincronizada",
            "synced"
        );

    } else {

        setConfigStatus(
            "Aguardando confirmação da tag",
            "pending"
        );
    }
}


function listenConfig() {

    if (unsubscribeConfig) {

        unsubscribeConfig();

        unsubscribeConfig = null;
    }

    setConfigStatus("Carregando configuração...");

    const configRef = ref(db, CONFIG_PATH);

    unsubscribeConfig = onValue(

        configRef,

        (snapshot) => {

            currentConfig = snapshot.val() || {};

            if (!configLoaded) {

                const threshold =
                    currentConfig.desired?.impact_threshold_mps2;

                configElements.input.value =
                    isValidThreshold(threshold)
                        ? threshold
                        : "";
            }

            configLoaded = true;

            configElements.saveButton.disabled = saving;

            renderConfig(currentConfig);

            updateConversion();
        },

        (error) => {

            console.error(
                "Erro ao consultar configuração:",
                error
            );

            clearConfig();

            setConfigStatus(
                "Erro ao carregar configuração",
                "error"
            );
        }
    );
}


async function saveConfig(event) {

    event.preventDefault();

    if (!auth.currentUser || !configLoaded || saving) {
        return;
    }

    const threshold =
        configElements.input.valueAsNumber;

    if (!isValidThreshold(threshold)) {

        configElements.feedback.textContent =
            "Informe um limite entre 10 e 100 m/s².";

        return;
    }

    const currentSession = sessionVersion;

    saving = true;

    configElements.saveButton.disabled = true;

    configElements.feedback.textContent = "";

    renderConfig(currentConfig);

    try {

        const config = {

            version: crypto.randomUUID(),

            impact_threshold_mps2: threshold
        };

        await set(
            ref(db, `${CONFIG_PATH}/desired`),
            config
        );

        if (currentSession === sessionVersion) {

            configElements.feedback.textContent =
                "Solicitação registrada no Firebase.";
        }

    } catch (error) {

        console.error(
            "Erro ao salvar configuração:",
            error
        );

        if (currentSession === sessionVersion) {

            configElements.feedback.textContent =
                "Não foi possível salvar a configuração.";
        }

    } finally {

        if (currentSession === sessionVersion) {

            saving = false;

            configElements.saveButton.disabled =
                !auth.currentUser || !configLoaded;

            renderConfig(currentConfig);
        }
    }
}

function clearConfig() {

    currentConfig = {};

    configLoaded = false;

    configElements.desired.textContent = "--";

    configElements.reported.textContent = "--";

    configElements.lastUpdate.textContent =
        "Última confirmação: --";

    configElements.feedback.textContent = "";

    configElements.input.value = "";

    configElements.saveButton.disabled = true;

    updateConversion();

    setConfigStatus("Aguardando dados...");
}

onAuthStateChanged(auth, (user) => {

    sessionVersion++;

    if (unsubscribeConfig) {

        unsubscribeConfig();

        unsubscribeConfig = null;
    }

    saving = false;

    clearConfig();

    if (!user) {

        setConfigStatus(
            "Usuário não autenticado",
            "error"
        );

        return;
    }

    listenConfig();
});

configElements.input.addEventListener(
    "input",
    updateConversion
);

configElements.form.addEventListener(
    "submit",
    saveConfig
);