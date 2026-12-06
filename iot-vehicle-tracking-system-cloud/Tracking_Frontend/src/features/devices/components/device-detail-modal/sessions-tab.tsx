'use client';

import { Badge } from '@/components/ui/badge';
import { Button } from '@/components/ui/button';
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card';
import { formatDateTime, formatDuration, formatNumber } from '@/lib/utils/date/format';
import { SESSION_STATUS_LABELS } from '@/features/devices/components/device-constants';
import { EmptyState } from '@/components/common/empty-state';
import { DeviceDetailEmptyState } from './empty-state';
import { useDeviceDetailModal } from './modal-context';
import { resolveSessionsTabState } from './sessions-tab-state';

export const SessionsTab = ({
  embedded = false,
}: {
  embedded?: boolean;
}) => {
  const {
    sessions,
    sessionsHasMore,
    onSessionsLoadMore,
    sessionsLoading,
    sessionsError,
    onSessionsRetry,
  } = useDeviceDetailModal();

  const state = resolveSessionsTabState({
    isError: sessionsError,
    isLoading: sessionsLoading,
    sessionCount: sessions.length,
  });

  if (state === 'error' && sessions.length === 0) {
    return (
      <EmptyState
        title="Không thể tải lịch sử phiên"
        description="Đã xảy ra lỗi khi lấy danh sách phiên. Vui lòng thử lại."
        action={{ label: 'Thử lại', onClick: onSessionsRetry }}
      />
    );
  }

  if (state === 'empty') {
    return (
      <DeviceDetailEmptyState
        title="Chưa có phiên chạy"
        description="Danh sách phiên sẽ hiển thị sau khi thiết bị bắt đầu và kết thúc ít nhất một chu kỳ chạy."
      />
    );
  }

  if (state === 'loading') {
    return <div className="py-8 text-center text-sm text-muted-foreground">Đang tải danh sách phiên...</div>;
  }

  const content = (
    <div className="space-y-3">
      {state === 'error' ? (
        <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-destructive/40 bg-destructive/5 p-3 text-sm">
          <p>Không thể tải thêm lịch sử phiên. Vui lòng thử lại.</p>
          <Button variant="outline" onClick={onSessionsRetry}>Thử lại</Button>
        </div>
      ) : null}
      {sessions.map((session) => (
        <Card key={session.id}>
          <CardHeader className="pb-2">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <CardTitle className="text-sm">Phiên #{session.id}</CardTitle>
              <Badge variant="outline">{SESSION_STATUS_LABELS[session.status] ?? session.status}</Badge>
            </div>
          </CardHeader>
          <CardContent className="grid grid-cols-2 gap-3 text-sm lg:grid-cols-4">
            <div>
              <p className="text-xs text-muted-foreground">Bắt đầu</p>
              <p className="font-medium">{formatDateTime(session.serverSessionStart)}</p>
            </div>
            <div>
              <p className="text-xs text-muted-foreground">Kết thúc</p>
              <p className="font-medium">{formatDateTime(session.serverSessionEnd)}</p>
            </div>
            <div>
              <p className="text-xs text-muted-foreground">Thời lượng</p>
              <p className="font-medium">{formatDuration(session.uptime ?? 0)}</p>
            </div>
            <div>
              <p className="text-xs text-muted-foreground">Số điểm dữ liệu</p>
              <p className="font-medium">{formatNumber(session.dataPointsCount)}</p>
            </div>
          </CardContent>
        </Card>
      ))}

      <div className="flex justify-center">
        <Button variant="outline" onClick={onSessionsLoadMore} disabled={!sessionsHasMore || sessionsLoading}>
          {sessionsLoading ? 'Đang tải...' : sessionsHasMore ? 'Tải thêm phiên' : 'Đã tải hết'}
        </Button>
      </div>
    </div>
  );

  if (embedded) {
    return content;
  }

  return (
    content
  );
};
