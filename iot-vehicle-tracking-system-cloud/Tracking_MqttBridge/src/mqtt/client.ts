import fs from 'node:fs';
import mqtt, { MqttClient, IClientOptions } from 'mqtt';
import { mqttConfig } from '../config/env';
import { logger } from '../infrastructure/logger';

let client: MqttClient | null = null;
let publisherClient: MqttClient | null = null;

const CLIENT_ID = 'mqtt-bridge-production';

/**
 * Internal events are published on their own connection. MQTT.js processes
 * incoming packets one at a time and only reads the next packet after the
 * current QoS1 PUBLISH is acknowledged. A device handler that awaits the
 * PUBACK of an internal QoS1 publish on the ingress connection would wait for
 * a packet that connection can no longer read, so ingress stalls until the
 * keepalive times out and the broker replays the same packet again.
 */
const PUBLISHER_CLIENT_ID = `${CLIENT_ID}-publisher`;

const createConnection = (
  clientId: string,
  onClientCreated?: (client: MqttClient) => void,
): { created: MqttClient; connected: Promise<MqttClient> } | { error: unknown } => {
  const protocol = mqttConfig.useTls ? 'mqtts' : 'mqtt';
  const port = mqttConfig.useTls ? mqttConfig.tlsPort : mqttConfig.port;
  const brokerUrl = `${protocol}://${mqttConfig.host}:${port}`;

  const options: IClientOptions = {
    clientId,
    clean: false,
    username: mqttConfig.username,
    password: mqttConfig.password,
    reconnectPeriod: 5000,
    connectTimeout: 30000,
    keepalive: 60,
  };

  if (mqttConfig.useTls) {
    options.rejectUnauthorized = mqttConfig.rejectUnauthorized;
    options.servername = mqttConfig.servername;

    if (mqttConfig.caCertPath) {
      try {
        options.ca = fs.readFileSync(mqttConfig.caCertPath);
      } catch (err) {
        logger.error(
          { err, caCertPath: mqttConfig.caCertPath, event: 'mqtt_ca_cert_load_failed' },
          'MQTT CA certificate load failed',
        );
        return { error: err };
      }
    }
  }

  logger.info({ brokerUrl, clientId, event: 'mqtt_connecting' }, 'MQTT connection starting');
  const created = mqtt.connect(brokerUrl, options);

  // Install application listeners before the broker can replay a queued QoS1
  // PUBLISH from a persistent session. A post-connect listener is too late.
  try {
    onClientCreated?.(created);
  } catch (error) {
    created.end(true);
    return { error };
  }

  const connected = new Promise<MqttClient>((resolve, reject) => {
    created.on('connect', () => {
      logger.info({ brokerUrl, clientId, event: 'mqtt_connected' }, 'MQTT connected');
      resolve(created);
    });

    created.on('error', (err) => {
      logger.error({ err, brokerUrl, clientId, event: 'mqtt_connection_error' }, 'MQTT connection error');
      if (!created.connected) {
        reject(err);
      }
    });
  });

  created.on('reconnect', () => {
    logger.warn({ brokerUrl, clientId, event: 'mqtt_reconnecting' }, 'MQTT reconnecting');
  });

  created.on('close', () => {
    logger.warn({ brokerUrl, clientId, event: 'mqtt_connection_closed' }, 'MQTT connection closed');
  });

  created.on('offline', () => {
    logger.warn({ brokerUrl, clientId, event: 'mqtt_client_offline' }, 'MQTT client offline');
  });

  return { created, connected };
};

/**
 * Connect the device ingress client to EMQX with a persistent session.
 * Supports both MQTT and MQTTS based on config.
 */
export const connectMqtt = (onClientCreated?: (client: MqttClient) => void): Promise<MqttClient> => {
  const result = createConnection(CLIENT_ID, onClientCreated);
  if ('error' in result) {
    return Promise.reject(result.error);
  }
  client = result.created;
  return result.connected;
};

/**
 * Connect the dedicated internal-event publisher. Connect it before the
 * ingress client so replayed device packets can publish internal events.
 */
export const connectPublisherMqtt = (): Promise<MqttClient> => {
  const result = createConnection(PUBLISHER_CLIENT_ID);
  if ('error' in result) {
    return Promise.reject(result.error);
  }
  publisherClient = result.created;
  return result.connected;
};

const endClient = (target: MqttClient | null, clientId: string): Promise<void> =>
  new Promise((resolve) => {
    if (!target) {
      resolve();
      return;
    }
    target.end(false, {}, () => {
      logger.info({ clientId, event: 'mqtt_disconnected' }, 'MQTT disconnected');
      resolve();
    });
  });

/**
 * Disconnect the ingress client first so no new device work starts, then the
 * publisher so in-flight internal events can still complete.
 */
export const disconnectMqtt = async (): Promise<void> => {
  await endClient(client, CLIENT_ID);
  client = null;
  await endClient(publisherClient, PUBLISHER_CLIENT_ID);
  publisherClient = null;
};

/**
 * Get the dedicated internal-event publisher client.
 */
export const getPublisherClient = (): MqttClient | null => {
  return publisherClient;
};

/**
 * Get the current MQTT client instance.
 */
export const getClient = (): MqttClient | null => {
  return client;
};

/**
 * Publish a message to a device-specific topic.
 */
export const publishToDevice = (
  deviceId: string,
  topic: string,
  payload: Record<string, unknown>,
  qos: 0 | 1 | 2 = 1,
): void => {
  if (!client?.connected) {
    logger.warn({ deviceId, topic, qos, event: 'device_publish_skipped', reason: 'mqtt_not_connected' }, 'Device publish skipped');
    return;
  }

  const fullTopic = `v1/${deviceId}/${topic}`;
  client.publish(fullTopic, JSON.stringify(payload), { qos }, (err) => {
    if (err) {
      logger.error({ err, deviceId, topic: fullTopic, qos, event: 'device_publish_failed' }, 'Device publish failed');
    }
  });
};
