/**
 * The small pieces every page reuses.
 *
 * Three of these -- Loading, Failed and Empty -- exist because every page
 * has the same four states: loading, failed, empty, and full. Writing them
 * out per page is how a dashboard ends up with one screen that says
 * "no files yet" and another that shows a blank table and no explanation.
 */

import type { ReactNode } from 'react'

import { ApiError } from '../api/client'

export function Panel({ title, action, children }: { title?: string; action?: ReactNode; children: ReactNode }) {
  return (
    <section className="rounded-lg border border-edge bg-surface">
      {(title || action) && (
        <header className="flex items-center justify-between border-b border-edge px-4 py-3">
          {title && <h2 className="text-sm font-semibold text-ink">{title}</h2>}
          {action}
        </header>
      )}
      {children}
    </section>
  )
}

export function Loading({ label = 'Loading' }: { label?: string }) {
  return (
    <div className="flex items-center gap-3 px-4 py-10 text-sm text-ink-dim" role="status">
      <span className="size-3 animate-pulse rounded-full bg-accent" aria-hidden />
      {label}…
    </div>
  )
}

/**
 * A failure the user can act on.
 *
 * The request id is shown because the server logs one per request: it is
 * the only thing that connects "it broke" to the line that says why.
 */
export function Failed({ error, onRetry }: { error: unknown; onRetry?: () => void }) {
  const api = error instanceof ApiError ? error : null
  const message = error instanceof Error ? error.message : String(error)

  return (
    <div className="m-4 rounded-md border border-red-900/60 bg-red-950/40 px-4 py-3 text-sm" role="alert">
      <p className="font-medium text-red-200">{message}</p>
      {api?.requestId && (
        <p className="mt-1 text-xs text-red-300/70">
          Request <span className="mono">{api.requestId}</span>
        </p>
      )}
      {onRetry && (
        <button
          onClick={onRetry}
          className="mt-3 rounded border border-red-800 px-2.5 py-1 text-xs text-red-200 hover:bg-red-900/40"
        >
          Try again
        </button>
      )}
    </div>
  )
}

export function Empty({ children }: { children: ReactNode }) {
  return <p className="px-4 py-10 text-center text-sm text-ink-faint">{children}</p>
}

export function Stat({ label, value, hint }: { label: string; value: string; hint?: string }) {
  return (
    <div className="rounded-lg border border-edge bg-surface px-4 py-3">
      <p className="text-xs uppercase tracking-wide text-ink-faint">{label}</p>
      <p className="mt-1 text-2xl font-semibold tabular-nums text-ink">{value}</p>
      {hint && <p className="mt-0.5 text-xs text-ink-dim">{hint}</p>}
    </div>
  )
}

type Tone = 'neutral' | 'good' | 'warn' | 'bad' | 'info'

const toneStyles: Record<Tone, string> = {
  neutral: 'bg-surface-raised text-ink-dim border-edge',
  good: 'bg-emerald-950/50 text-emerald-300 border-emerald-900/60',
  warn: 'bg-amber-950/50 text-amber-300 border-amber-900/60',
  bad: 'bg-red-950/50 text-red-300 border-red-900/60',
  info: 'bg-sky-950/50 text-sky-300 border-sky-900/60',
}

export function Badge({ tone = 'neutral', children }: { tone?: Tone; children: ReactNode }) {
  return (
    <span
      className={`inline-flex items-center rounded border px-1.5 py-0.5 text-xs font-medium ${toneStyles[tone]}`}
    >
      {children}
    </span>
  )
}

export function Button({
  children,
  onClick,
  variant = 'secondary',
  disabled,
  type = 'button',
}: {
  children: ReactNode
  onClick?: () => void
  variant?: 'primary' | 'secondary' | 'danger'
  disabled?: boolean
  type?: 'button' | 'submit'
}) {
  const styles = {
    primary: 'bg-accent-dim text-ink hover:bg-accent/80 border-transparent',
    secondary: 'bg-surface-raised text-ink-dim hover:text-ink border-edge',
    danger: 'bg-transparent text-red-300 hover:bg-red-950/50 border-red-900/60',
  }[variant]

  return (
    <button
      type={type}
      onClick={onClick}
      disabled={disabled}
      className={`rounded border px-3 py-1.5 text-sm font-medium transition-colors disabled:cursor-not-allowed disabled:opacity-50 ${styles}`}
    >
      {children}
    </button>
  )
}

export function Table({ head, children }: { head: ReactNode; children: ReactNode }) {
  return (
    <div className="overflow-x-auto">
      <table className="w-full text-left text-sm">
        <thead className="border-b border-edge text-xs uppercase tracking-wide text-ink-faint">
          {head}
        </thead>
        <tbody className="divide-y divide-edge/60">{children}</tbody>
      </table>
    </div>
  )
}
