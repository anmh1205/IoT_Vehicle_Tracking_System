import { createRetryableBatchQueue, type RetryableBatchQueueOptions } from './retryable-batch-queue';

interface Entry<T> {
  value: T;
  settle: (error?: Error) => void;
}

/** Acknowledgements are tied to COMMIT, not admission to the volatile queue. */
export const createCommittedBatchQueue = <T>(
  options: RetryableBatchQueueOptions<T> & { waitTimeoutMs: number },
) => {
  const waiters = new Set<Entry<T>>();
  let stopped = false;
  const queue = createRetryableBatchQueue<Entry<T>>({
    ...options,
    writeBatch: async (entries) => {
      try {
        await options.writeBatch(entries.map((entry) => entry.value));
        entries.forEach((entry) => entry.settle());
      } catch (error) {
        const failure = error instanceof Error ? error : new Error(String(error));
        entries.forEach((entry) => entry.settle(failure));
        throw error;
      }
    },
    onDropped: (entry) => {
      entry.settle(new Error('Device update dropped because the batch queue is full'));
      options.onDropped(entry.value);
    },
  });

  const rejectWaiters = (error: Error) => {
    for (const entry of waiters) entry.settle(error);
  };

  // MQTT.js serializes QoS1 ingress, so waiting for the periodic timer would
  // otherwise limit the entire connection to one message per interval.
  let draining = false;
  const kick = () => {
    if (draining || stopped) return;
    draining = true;
    void Promise.resolve().then(async () => {
      try {
        while (!stopped && queue.pendingCount() > 0) {
          if (!await queue.flush()) break; // A failed batch waits for backoff.
        }
      } finally {
        draining = false;
      }
    });
  };

  return {
    enqueue(value: T): Promise<void> {
      if (stopped) return Promise.reject(new Error('Device batch writer is stopping'));
      return new Promise<void>((resolve, reject) => {
        const timer = setTimeout(() => entry.settle(new Error('Timed out waiting for device update commit')), options.waitTimeoutMs);
        const entry: Entry<T> = {
          value,
          settle: (error) => {
            if (!waiters.delete(entry)) return;
            clearTimeout(timer);
            if (error) reject(error);
            else resolve();
          },
        };
        waiters.add(entry);
        queue.enqueue(entry);
        kick();
      });
    },
    async flush(force = false) {
      const accepted = await queue.flush(force);
      if (accepted && queue.pendingCount() > 0) kick();
      return accepted;
    },
    pendingCount: () => queue.pendingCount(),
    async stop(): Promise<void> {
      stopped = true;
      try {
        while (queue.pendingCount() > 0) {
          let timer: ReturnType<typeof setTimeout> | undefined;
          try {
            const accepted = await Promise.race([
              queue.flush(true),
              new Promise<never>((_, reject) => {
                timer = setTimeout(() => reject(new Error('Timed out flushing device updates during shutdown')), options.waitTimeoutMs);
              }),
            ]);
            if (!accepted) throw new Error('MQTT Bridge stopped with uncommitted device updates in memory');
          } finally {
            if (timer) clearTimeout(timer);
          }
        }
      } catch (error) {
        rejectWaiters(error instanceof Error ? error : new Error(String(error)));
        throw error;
      }
    },
  };
};
