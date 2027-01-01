/**
 * UIKitCore-inspired sheet physics & detent math
 * (derived from _UISheetInteraction.m & SheetLayoutInfo.swift).
 */

/** UIKit _UIScrollViewRubberBandCoefficient */
export const RUBBER_BAND_COEFFICIENT = 0.55;
export const RUBBER_BAND_DIMENSION = 140;

/** UIKit _UIInternalPreference_MinimumSheetSwipeInterval (seconds -> ms) */
export const MIN_SHEET_SWIPE_INTERVAL_MS = 400;

/**
 * Exact UIKitCore sheet spring curves from _UISheetPresentationMetrics.m:
 * - Default:    dampingRatio = 1.0, response = 0.3441442326 (critically damped, zero overshoot)
 * - High-speed: dampingRatio = 0.8, response = 0.3441442326 (1.5% settle on fast flicks)
 */
export const SPRING_DURATION_MS = 520;

export const SPRING_EASING =
  'linear(0, 0.0525, 0.1664, 0.2993, 0.4289, 0.5448, 0.6432, 0.724, 0.7888, 0.8397, 0.8793, 0.9096, 0.9327, 0.9501, 0.9632, 0.9729, 0.9801, 0.9855, 0.9894, 0.9923, 0.9944, 0.9959, 0.9971, 0.9979, 0.9985, 0.9989, 1)';

export const SPRING_EASING_HIGH_SPEED =
  'linear(0, 0.0548, 0.1797, 0.3313, 0.4826, 0.6186, 0.7325, 0.8228, 0.8908, 0.9396, 0.9729, 0.9941, 1.0065, 1.0128, 1.015, 1.0148, 1.0132, 1.0109, 1.0086, 1.0064, 1.0046, 1.0031, 1.002, 1.0011, 1.0006, 1.0002, 1)';

/**
 * Hyperbolic rubber-band clamping used by UIScrollView / _UISheetInteraction.
 * @param {number} distance - Positive distance past boundary (px)
 * @param {number} [dimension] - Rubber band dimension (px)
 * @param {number} [coeff] - Rubber band coefficient
 */
export function rubberBand(
  distance,
  dimension = RUBBER_BAND_DIMENSION,
  coeff = RUBBER_BAND_COEFFICIENT
) {
  if (distance <= 0) return 0;
  return (distance * coeff * dimension) / (dimension + coeff * distance);
}

/**
 * Resolve a list of detent specs into sorted ascending heights (px).
 * Detent format:
 *   { id: string, height: number | `${number}%` | 'fit' }
 *
 * @param {Array<{ id: string, height: number | string }>} detents
 * @param {number} viewportHeight - Available layout height (dvh in px)
 * @param {number} contentHeight - Intrinsic content height (for 'fit')
 */
export function resolveDetents(detents, viewportHeight, contentHeight = 320) {
  const maxAllowed = Math.max(120, viewportHeight - 12);
  // Filter detents by optional `minViewportHeight` (always keep at least the last detent)
  const eligible = detents.filter(
    (d) => !d.minViewportHeight || viewportHeight >= d.minViewportHeight
  );
  const activeList = eligible.length > 0 ? eligible : detents.slice(-1);

  return activeList
    .map((d) => {
      let px;
      if (typeof d.height === 'number') {
        px = d.height;
      } else if (d.height === 'fit') {
        px = Math.min(contentHeight, maxAllowed);
      } else if (typeof d.height === 'string' && d.height.endsWith('%')) {
        px = (parseFloat(d.height) / 100) * viewportHeight;
      } else {
        px = parseFloat(d.height) || viewportHeight * 0.5;
      }
      return {
        id: d.id,
        px: Math.round(Math.max(64, Math.min(px, maxAllowed))),
      };
    })
    .sort((a, b) => a.px - b.px);
}

/**
 * Project release height using velocity and pick the target detent (or null to dismiss).
 *
 * @param {object} opts
 * @param {number} opts.currentHeight - Current visible sheet height (px)
 * @param {number} opts.velocityY - Pointer vertical velocity in px/ms (positive = dragging down)
 * @param {Array<{ id: string, px: number }>} opts.resolvedDetents - Sorted ascending
 * @param {boolean} opts.dismissible
 */
export function pickTargetDetent({
  currentHeight,
  velocityY,
  resolvedDetents,
  dismissible,
}) {
  if (!resolvedDetents.length) return null;

  // Project height ~180ms forward with momentum (velocityY > 0 shrinks height)
  const projectedHeight = currentHeight - velocityY * 180;
  const lowest = resolvedDetents[0];

  if (dismissible) {
    const dismissThreshold = lowest.px * 0.55;
    if (projectedHeight < dismissThreshold || (currentHeight < lowest.px && velocityY > 0.65)) {
      return null; // dismiss
    }
  }

  let best = lowest;
  let bestDist = Math.abs(projectedHeight - lowest.px);
  for (let i = 1; i < resolvedDetents.length; i++) {
    const dist = Math.abs(projectedHeight - resolvedDetents[i].px);
    if (dist < bestDist) {
      best = resolvedDetents[i];
      bestDist = dist;
    }
  }
  return best;
}

/**
 * Compute continuous dimming ratio [0..1] based on current sheet height and
 * largestUndimmedDetent (replicates UIKit SheetLayoutInfo dimming transition).
 *
 * @param {number} currentHeight
 * @param {Array<{ id: string, px: number }>} resolvedDetents
 * @param {string | null | 'all'} largestUndimmedDetent
 */
export function computeDimRatio(currentHeight, resolvedDetents, largestUndimmedDetent) {
  if (!resolvedDetents.length || largestUndimmedDetent === 'all') return 0;

  if (largestUndimmedDetent == null) {
    // Dim smoothly from 0 -> lowest detent
    const lowest = resolvedDetents[0].px;
    return Math.max(0, Math.min(1, currentHeight / Math.max(lowest, 1)));
  }

  const undimmedIdx = resolvedDetents.findIndex((d) => d.id === largestUndimmedDetent);
  if (undimmedIdx === -1) {
    return Math.max(0, Math.min(1, currentHeight / Math.max(resolvedDetents[0].px, 1)));
  }

  const undimmedPx = resolvedDetents[undimmedIdx].px;
  if (currentHeight <= undimmedPx) return 0;

  const nextDetent = resolvedDetents[undimmedIdx + 1];
  if (!nextDetent) return 0; // largestUndimmedDetent is already the largest detent

  const span = Math.max(nextDetent.px - undimmedPx, 1);
  return Math.max(0, Math.min(1, (currentHeight - undimmedPx) / span));
}
