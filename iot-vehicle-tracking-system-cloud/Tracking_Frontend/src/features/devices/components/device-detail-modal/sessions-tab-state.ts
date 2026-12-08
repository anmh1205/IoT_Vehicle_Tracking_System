export type SessionsTabState = 'loading' | 'error' | 'empty' | 'content';

export const resolveSessionsTabState = (params: {
  isError: boolean;
  isLoading: boolean;
  sessionCount: number;
}): SessionsTabState => {
  if (params.isError) {
    return 'error';
  }
  if (params.isLoading && params.sessionCount === 0) {
    return 'loading';
  }
  if (params.sessionCount === 0) {
    return 'empty';
  }
  return 'content';
};
