import type { MqttClient } from 'mqtt';
import { DEVICE_TOPICS } from '../constants/topics';
import { logger } from '../infrastructure/logger';

/**
 * QoS mapping per topic pattern.
 * - rawdata: QoS 1 (live device state must commit before acknowledgement)
 * - rawdata/batch: QoS 1 (offline replay)
 * - status:  QoS 1 (important state transitions)
 * - events:  QoS 1 (errors/warnings must not be lost)
 * - firmware: QoS 1 (OTA progress is critical)
 * - command ack: QoS 1 (operator feedback must not be lost)
 */
const SUBSCRIPTION_QOS: Record<string, 0 | 1> = {
  [DEVICE_TOPICS.RAW_DATA]: 1,
  [DEVICE_TOPICS.RAW_DATA_BATCH]: 1,
  [DEVICE_TOPICS.STATUS]: 1,
  [DEVICE_TOPICS.EVENTS]: 1,
  [DEVICE_TOPICS.FIRMWARE]: 1,
  [DEVICE_TOPICS.COMMAND_ACK]: 1,
};

/**
 * Subscribe to all device topics on the MQTT client.
 * Returns a promise that resolves when all subscriptions are confirmed.
 */
export const subscribeToDeviceTopics = (client: MqttClient): Promise<void> => {
  const topicMap: Record<string, { qos: 0 | 1 }> = {};

  for (const topic of Object.values(DEVICE_TOPICS)) {
    topicMap[topic] = { qos: SUBSCRIPTION_QOS[topic] ?? 1 };
  }

  return new Promise((resolve, reject) => {
    client.subscribe(topicMap, (err, granted) => {
      if (err) {
        logger.error({ err, event: 'mqtt_subscribe_failed' }, 'MQTT topic subscription failed');
        reject(err);
        return;
      }

      // A successful network SUBACK may still deny individual topics (QoS 128)
      // or downgrade a critical QoS1 subscription. Neither is a ready bridge.
      const acknowledged = new Map((granted ?? []).map((grant) => [grant.topic, grant.qos]));
      for (const [topic, request] of Object.entries(topicMap)) {
        const grantedQos = acknowledged.get(topic);
        if (grantedQos === undefined || grantedQos === 128 || grantedQos < request.qos) {
          const failure = new Error(
            `MQTT subscribe not granted: topic=${topic} requested=${request.qos} granted=${grantedQos ?? 'missing'}`,
          );
          logger.error(
            { topic, requestedQos: request.qos, grantedQos, event: 'mqtt_subscribe_denied' },
            'Required MQTT topic subscription denied or downgraded',
          );
          reject(failure);
          return;
        }
        logger.info(
          { topic, qos: grantedQos, event: 'mqtt_topic_subscribed' },
          'MQTT topic subscribed',
        );
      }

      resolve();
    });
  });
};


/**
 * Verify broker SUBACK grants after *every* connection, not just bootstrap.
 * With clean:false the broker may lose a persistent session, and MQTT.js
 * reconnecting alone does not establish that critical topics remain granted.
 * Call before the initial connection can emit a replayed message.
 */
export const trackDeviceSubscriptions = (
  client: MqttClient,
  onState: (ready: boolean, error?: Error) => void,
): Promise<void> => {
  let epoch = 0;
  let initialSettled = false;
  let resolveInitial!: () => void;
  let rejectInitial!: (error: Error) => void;
  const initialReady = new Promise<void>((resolve, reject) => {
    resolveInitial = resolve;
    rejectInitial = reject;
  });

  client.on('close', () => {
    epoch += 1;
    onState(false);
  });

  client.on('connect', () => {
    const currentEpoch = ++epoch;
    onState(false);
    void subscribeToDeviceTopics(client).then(
      () => {
        if (currentEpoch !== epoch) return; // Old socket/grant is stale.
        onState(true);
        if (!initialSettled) {
          initialSettled = true;
          resolveInitial();
        }
      },
      (reason: unknown) => {
        if (currentEpoch !== epoch) return;
        const error = reason instanceof Error ? reason : new Error(String(reason));
        onState(false, error);
        if (!initialSettled) {
          initialSettled = true;
          rejectInitial(error);
        }
      },
    );
  });

  return initialReady;
};
