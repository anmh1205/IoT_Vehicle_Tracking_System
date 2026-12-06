import test from 'node:test';
import assert from 'node:assert/strict';
import net from 'node:net';
import type { AddressInfo } from 'node:net';
import mqttPacket from 'mqtt-packet';
import mqtt from 'mqtt';

/**
 * Minimal in-process MQTT 3.1.1 broker: enough to exercise real MQTT.js
 * packet ordering (CONNECT, SUBSCRIBE, QoS1 PUBLISH/PUBACK, PINGREQ).
 */
const startBroker = async () => {
  const sessions: { clientId: string; socket: net.Socket; filters: string[] }[] = [];
  const pubacksFrom: { clientId: string; messageId: number }[] = [];
  const published: { clientId: string; topic: string }[] = [];
  let nextId = 1;

  const matches = (filter: string, topic: string): boolean => {
    const f = filter.split('/');
    const t = topic.split('/');
    if (f.length !== t.length) return false;
    return f.every((part, i) => part === '+' || part === t[i]);
  };
  const send = (socket: net.Socket, packet: Record<string, unknown>) =>
    socket.write(mqttPacket.generate(packet as never));

  const server = net.createServer((socket) => {
    const parser = mqttPacket.parser();
    let session: (typeof sessions)[number] | null = null;
    parser.on('packet', (packet: any) => {
      switch (packet.cmd) {
        case 'connect':
          session = { clientId: packet.clientId, socket, filters: [] };
          sessions.push(session);
          send(socket, { cmd: 'connack', returnCode: 0, sessionPresent: false });
          break;
        case 'subscribe':
          session!.filters.push(...packet.subscriptions.map((s: { topic: string }) => s.topic));
          send(socket, {
            cmd: 'suback',
            messageId: packet.messageId,
            granted: packet.subscriptions.map((s: { qos: number }) => s.qos),
          });
          break;
        case 'publish':
          published.push({ clientId: session!.clientId, topic: packet.topic });
          if (packet.qos > 0) send(socket, { cmd: 'puback', messageId: packet.messageId });
          for (const target of sessions) {
            if (!target.filters.some((filter) => matches(filter, packet.topic))) continue;
            send(target.socket, {
              cmd: 'publish',
              topic: packet.topic,
              payload: packet.payload,
              qos: 1,
              messageId: nextId++,
              retain: false,
              dup: false,
            });
          }
          break;
        case 'puback':
          pubacksFrom.push({ clientId: session!.clientId, messageId: packet.messageId });
          break;
        case 'pingreq':
          send(socket, { cmd: 'pingresp' });
          break;
        default:
          break;
      }
    });
    socket.on('data', (chunk) => parser.parse(chunk));
    socket.on('error', () => undefined);
  });

  await new Promise<void>((resolve) => server.listen(0, '127.0.0.1', resolve));
  return {
    port: (server.address() as AddressInfo).port,
    pubacksFrom,
    published,
    close: () => {
      for (const s of sessions) s.socket.destroy();
      return new Promise<void>((resolve) => server.close(() => resolve()));
    },
  };
};

const waitFor = async (condition: () => boolean, timeoutMs: number): Promise<boolean> => {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (condition()) return true;
    await new Promise((resolve) => setTimeout(resolve, 20));
  }
  return condition();
};

test('device QoS1 handler that awaits a critical internal event is PUBACKed', async (t) => {
  const broker = await startBroker();
  process.env.NODE_ENV = 'development';
  process.env.MQTT_HOST = '127.0.0.1';
  process.env.MQTT_PORT = String(broker.port);
  process.env.MQTT_USE_TLS = 'false';
  process.env.MQTT_PASSWORD = 'test-only';
  process.env.POSTGRESQL_PASSWORD = 'test-only';

  const { connectMqtt, connectPublisherMqtt, disconnectMqtt } = await import('../src/mqtt/client');
  const { installBridgeIngress } = await import('../src/mqtt/ingress');
  const { publishInternalEventDurable } = await import('../src/publishers/internal-event.publisher');

  const device = mqtt.connect(`mqtt://127.0.0.1:${broker.port}`, { clientId: 'device-under-test' });
  t.after(async () => {
    device.end(true);
    await disconnectMqtt();
    await broker.close();
  });

  let handled = 0;
  await connectPublisherMqtt();
  const ingress = await connectMqtt((client) => {
    installBridgeIngress(client, async () => {
      await publishInternalEventDurable('session', { device_id: 'device-under-test' });
      handled += 1;
    });
  });
  await ingress.subscribeAsync('v1/+/status', { qos: 1 });
  if (!device.connected) {
    await new Promise<void>((resolve) => device.once('connect', () => resolve()));
  }

  await device.publishAsync('v1/device-under-test/status', '{}', { qos: 1 });
  await device.publishAsync('v1/device-under-test/status', '{}', { qos: 1 });

  const ingressAcked = () =>
    broker.pubacksFrom.filter((ack) => ack.clientId === 'mqtt-bridge-production').length === 2;
  assert.equal(
    await waitFor(ingressAcked, 3000),
    true,
    'ingress connection must PUBACK both device packets after their internal events are accepted',
  );
  assert.equal(handled, 2);
  assert.deepEqual(
    broker.published
      .filter((p) => p.topic.startsWith('internal/'))
      .map((p) => p.clientId),
    ['mqtt-bridge-production-publisher', 'mqtt-bridge-production-publisher'],
  );
});
