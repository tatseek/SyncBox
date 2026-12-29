/**
 * Version history and restore (spec 20, page 5).
 *
 * Restore is the only destructive-looking button in the dashboard, so the
 * page says plainly what it does: it appends a new version carrying the
 * old content, and the versions in between stay. That is true, and knowing
 * it is what makes the button safe to press.
 */

import { useState } from 'react'
import { Link, useParams } from 'react-router-dom'

import { ApiError, api } from '../api/client'
import type { FileVersion } from '../api/types'
import { bytes, dateTime, relative, shortHash } from '../components/format'
import { Badge, Button, Empty, Failed, Loading, Panel, Table } from '../components/ui'
import { useAsync } from '../components/useAsync'

export function Versions() {
  const { fileId = '' } = useParams()
  const file = useAsync(() => api.file(fileId), [fileId])
  const versions = useAsync(() => api.versions(fileId), [fileId])

  const [restoring, setRestoring] = useState<string | null>(null)
  const [notice, setNotice] = useState<string | null>(null)
  const [problem, setProblem] = useState<string | null>(null)

  async function restore(version: FileVersion) {
    setRestoring(version.id)
    setNotice(null)
    setProblem(null)
    try {
      const result = await api.restore(fileId, version.id)
      setNotice(
        `Version ${version.version_number} is current again, as version ${result.version.version_number}.`,
      )
      versions.reload()
      file.reload()
    } catch (cause) {
      setProblem(cause instanceof ApiError ? cause.message : 'the restore did not go through')
    } finally {
      setRestoring(null)
    }
  }

  if (file.loading && !file.data) return <Loading label="Reading the file" />
  if (file.error) return <Failed error={file.error} onRetry={file.reload} />
  if (!file.data) return null

  const record = file.data
  const list = [...(versions.data?.versions ?? [])].sort(
    (a, b) => b.version_number - a.version_number,
  )

  return (
    <div className="space-y-6">
      <div>
        <Link to="/files" className="text-xs text-accent hover:underline">
          ← All files
        </Link>
        <h1 className="mono mt-2 text-lg text-ink">{record.relative_path}</h1>
        <div className="mt-2 flex flex-wrap items-center gap-2 text-xs text-ink-faint">
          <Badge tone={record.entry_type === 'directory' ? 'neutral' : 'info'}>
            {record.entry_type}
          </Badge>
          {record.is_deleted && <Badge tone="bad">deleted</Badge>}
          <span>
            moved or deleted {record.path_generation}{' '}
            {record.path_generation === 1 ? 'time' : 'times'}
          </span>
        </div>
      </div>

      {notice && (
        <p className="rounded border border-emerald-900/60 bg-emerald-950/40 px-4 py-2 text-sm text-emerald-200">
          {notice}
        </p>
      )}
      {problem && (
        <p className="rounded border border-red-900/60 bg-red-950/40 px-4 py-2 text-sm text-red-200" role="alert">
          {problem}
        </p>
      )}

      <Panel title="Version history">
        {versions.loading && !versions.data ? (
          <Loading />
        ) : versions.error ? (
          <Failed error={versions.error} onRetry={versions.reload} />
        ) : list.length === 0 ? (
          <Empty>
            This entry has no versions. Directories never do: only file content is versioned.
          </Empty>
        ) : (
          <>
            <Table
              head={
                <tr>
                  <th className="px-4 py-2 font-medium">Version</th>
                  <th className="px-4 py-2 font-medium">Content</th>
                  <th className="px-4 py-2 text-right font-medium">Size</th>
                  <th className="px-4 py-2 text-right font-medium">Created</th>
                  <th className="px-4 py-2 text-right font-medium"> </th>
                </tr>
              }
            >
              {list.map((version) => {
                const current = version.id === record.current_version_id
                return (
                  <tr key={version.id} className="hover:bg-surface-raised/50">
                    <td className="px-4 py-2">
                      <span className="tabular-nums text-ink">#{version.version_number}</span>
                      {current && (
                        <span className="ml-2">
                          <Badge tone="good">current</Badge>
                        </span>
                      )}
                    </td>
                    <td className="mono px-4 py-2 text-xs text-ink-faint" title={version.content_hash}>
                      {shortHash(version.content_hash)}
                    </td>
                    <td className="px-4 py-2 text-right tabular-nums text-ink-dim">
                      {bytes(version.size_bytes)}
                    </td>
                    <td className="px-4 py-2 text-right text-ink-faint" title={dateTime(version.created_at)}>
                      {relative(version.created_at)}
                    </td>
                    <td className="px-4 py-2 text-right">
                      {!current && !record.is_deleted && (
                        <Button onClick={() => void restore(version)} disabled={restoring !== null}>
                          {restoring === version.id ? 'Restoring…' : 'Restore'}
                        </Button>
                      )}
                    </td>
                  </tr>
                )
              })}
            </Table>

            <p className="border-t border-edge px-4 py-3 text-xs text-ink-faint">
              Restoring adds a new version carrying the old content. Nothing is deleted, and no
              bytes are transferred: the content is already stored. Every device will pick the
              change up on its next pass.
            </p>
          </>
        )}
      </Panel>
    </div>
  )
}
