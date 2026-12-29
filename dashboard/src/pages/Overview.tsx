/**
 * Sync status, storage usage and recent activity (spec 20, page 2).
 *
 * The question this page answers is "is anything wrong?", so open errors
 * come first and everything else follows. A page that led with a storage
 * figure would bury the one thing worth acting on.
 */

import { Link } from 'react-router-dom'

import { api } from '../api/client'
import { bytes, count, relative } from '../components/format'
import { Badge, Empty, Failed, Loading, Panel, Stat, Table } from '../components/ui'
import { useAsync } from '../components/useAsync'
import { EventBadge } from './Activity'

export function Overview() {
  const overview = useAsync(() => api.overview(), [])
  const recent = useAsync(() => api.activity({ limit: 8 }), [])

  if (overview.loading && !overview.data) return <Loading label="Reading your account" />
  if (overview.error) return <Failed error={overview.error} onRetry={overview.reload} />
  if (!overview.data) return null

  const summary = overview.data
  const saved = summary.deduplicated_bytes

  return (
    <div className="space-y-6">
      {summary.open_errors > 0 && (
        <Link
          to="/settings"
          className="block rounded-lg border border-red-900/60 bg-red-950/40 px-4 py-3 text-sm transition-colors hover:bg-red-950/60"
        >
          <span className="font-medium text-red-200">
            {count(summary.open_errors)} unresolved{' '}
            {summary.open_errors === 1 ? 'error' : 'errors'}
          </span>
          <span className="ml-2 text-red-300/80">— a device is reporting a problem. Review them →</span>
        </Link>
      )}

      <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-4">
        <Stat
          label="Stored"
          value={bytes(summary.stored_bytes)}
          hint={
            saved > 0
              ? `${bytes(saved)} saved by deduplication`
              : `${bytes(summary.logical_bytes)} of file content`
          }
        />
        <Stat
          label="Files"
          value={count(summary.files)}
          hint={
            summary.deleted_files > 0
              ? `${count(summary.deleted_files)} deleted, kept as history`
              : `across ${count(summary.sync_roots)} ${summary.sync_roots === 1 ? 'folder' : 'folders'}`
          }
        />
        <Stat
          label="Versions"
          value={count(summary.versions)}
          hint="every change ever committed"
        />
        <Stat
          label="Devices"
          value={count(summary.devices)}
          hint={
            summary.revoked_devices > 0
              ? `${count(summary.revoked_devices)} revoked`
              : summary.last_change_at
                ? `last change ${relative(summary.last_change_at)}`
                : 'nothing synchronized yet'
          }
        />
      </div>

      <Panel
        title="Recent activity"
        action={
          <Link to="/activity" className="text-xs text-accent hover:underline">
            See all
          </Link>
        }
      >
        {recent.loading && !recent.data ? (
          <Loading />
        ) : recent.error ? (
          <Failed error={recent.error} onRetry={recent.reload} />
        ) : !recent.data || recent.data.activity.length === 0 ? (
          <Empty>
            Nothing has synchronized yet. Point the client at a folder and its changes will appear
            here.
          </Empty>
        ) : (
          <Table
            head={
              <tr>
                <th className="px-4 py-2 font-medium">What</th>
                <th className="px-4 py-2 font-medium">Path</th>
                <th className="px-4 py-2 font-medium">Device</th>
                <th className="px-4 py-2 text-right font-medium">When</th>
              </tr>
            }
          >
            {recent.data.activity.map((entry) => (
              <tr key={`${entry.sync_root_id}-${entry.event_seq}`} className="hover:bg-surface-raised/50">
                <td className="px-4 py-2">
                  <EventBadge type={entry.event_type} />
                </td>
                <td className="mono px-4 py-2 text-ink-dim">
                  <Link to={`/files/${entry.file_id}`} className="hover:text-ink hover:underline">
                    {entry.path}
                  </Link>
                </td>
                <td className="px-4 py-2 text-ink-faint">
                  {entry.device_name ?? <span className="text-ink-faint/60">—</span>}
                </td>
                <td
                  className="px-4 py-2 text-right text-ink-faint"
                  title={new Date(entry.created_at * 1000).toLocaleString()}
                >
                  {relative(entry.created_at)}
                </td>
              </tr>
            ))}
          </Table>
        )}
      </Panel>

      <Panel title="Storage">
        <dl className="divide-y divide-edge/60 text-sm">
          <Row label="Content stored on the server" value={bytes(summary.stored_bytes)} />
          <Row
            label="Size of every version, added up"
            value={bytes(summary.logical_bytes)}
            note="What it would occupy if nothing were shared."
          />
          <Row
            label="Saved by deduplication"
            value={bytes(saved)}
            note="Identical content is stored once per account, however many files or versions point at it."
            tone={saved > 0 ? 'good' : undefined}
          />
          <Row label="Directories tracked" value={count(summary.directories)} />
        </dl>
      </Panel>
    </div>
  )
}

function Row({
  label,
  value,
  note,
  tone,
}: {
  label: string
  value: string
  note?: string
  tone?: 'good'
}) {
  return (
    <div className="flex items-start justify-between gap-6 px-4 py-3">
      <div>
        <dt className="text-ink-dim">{label}</dt>
        {note && <p className="mt-0.5 max-w-prose text-xs text-ink-faint">{note}</p>}
      </div>
      <dd className="shrink-0 tabular-nums">
        {tone === 'good' ? <Badge tone="good">{value}</Badge> : <span className="text-ink">{value}</span>}
      </dd>
    </div>
  )
}
