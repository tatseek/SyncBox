/**
 * Turning server values into something a person can read.
 *
 * Kept together so every page renders a byte count and a timestamp the
 * same way. A dashboard that says "2.1 MB" on one page and "2,097,152" on
 * another makes the reader do arithmetic to check they agree.
 */

/** Binary units, because that is what a filesystem reports. */
export function bytes(value: number): string {
  if (value === 0) return '0 B'
  const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB']
  const exponent = Math.min(Math.floor(Math.log(value) / Math.log(1024)), units.length - 1)
  const scaled = value / 1024 ** exponent
  // No decimals on whole bytes: "512 B" rather than "512.0 B".
  const digits = exponent === 0 ? 0 : scaled >= 100 ? 0 : 1
  return `${scaled.toFixed(digits)} ${units[exponent]}`
}

export function count(value: number): string {
  return value.toLocaleString()
}

/** Seconds since the epoch, in the reader's own timezone. */
export function dateTime(seconds: number): string {
  return new Date(seconds * 1000).toLocaleString()
}

/**
 * "4 minutes ago". Falls back to a date past a week, where a relative time
 * stops being easier to read than the real one.
 */
export function relative(seconds: number): string {
  const delta = Date.now() / 1000 - seconds
  if (delta < 45) return 'just now'

  const steps: [number, Intl.RelativeTimeFormatUnit][] = [
    [60, 'second'],
    [3600, 'minute'],
    [86400, 'hour'],
    [604800, 'day'],
  ]

  const formatter = new Intl.RelativeTimeFormat(undefined, { numeric: 'auto' })
  let previous = 1
  for (const [limit, unit] of steps) {
    if (delta < limit) return formatter.format(-Math.round(delta / previous), unit)
    previous = limit
  }
  return dateTime(seconds)
}

/** The last segment of a path, for a column too narrow for the whole thing. */
export function basename(path: string): string {
  const cut = path.lastIndexOf('/')
  return cut === -1 ? path : path.slice(cut + 1)
}

export function dirname(path: string): string {
  const cut = path.lastIndexOf('/')
  return cut === -1 ? '' : path.slice(0, cut)
}

/** First twelve hex characters: enough to recognise, short enough to show. */
export function shortHash(hash: string): string {
  return hash.slice(0, 12)
}
