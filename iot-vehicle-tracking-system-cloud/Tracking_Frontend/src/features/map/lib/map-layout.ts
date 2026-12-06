import type { Point } from 'leaflet';

// The map center moves right so the marker appears at the center of the unobscured area.
export const offsetMapCenter = (point: Point, overlayWidth: number, mapWidth: number): [number, number] => [
  point.x + Math.min(Math.max(overlayWidth, 0), Math.max(mapWidth, 0)) / 2,
  point.y,
];

export const observeMapLayout = (
  container: HTMLElement,
  rail: HTMLElement | null,
  invalidate: () => void,
  setOverlayWidth: (width: number) => void,
) => {
  const update = () => {
    invalidate();
    const mapRect = container.getBoundingClientRect();
    const railRect = rail?.getBoundingClientRect();
    const overlap = railRect && railRect.width > 0
      ? Math.max(0, Math.min(mapRect.right, railRect.right) - Math.max(mapRect.left, railRect.left))
      : 0;
    setOverlayWidth(overlap);
  };
  const observer = typeof ResizeObserver === 'undefined' ? null : new ResizeObserver(update);
  observer?.observe(container);
  if (rail) observer?.observe(rail);
  window.addEventListener('resize', update);
  update();
  return () => {
    observer?.disconnect();
    window.removeEventListener('resize', update);
  };
};

export const shouldRecenterDevice = ({
  sameDevice, focusRequested, moved, needsInitialZoom, overlayChanged, centerDistance,
}: {
  sameDevice: boolean;
  focusRequested: boolean;
  moved: boolean;
  needsInitialZoom: boolean;
  overlayChanged: boolean;
  centerDistance: number;
}) => !sameDevice || focusRequested || moved || needsInitialZoom || overlayChanged || centerDistance >= 4;
