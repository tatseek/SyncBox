/**
 * Registered devices and last-seen status (spec 20, page 4).
 *
 * Revoking is the one action here, and it is the account's security
 * control: it burns the device's refresh chain, so a machine that has been
 * lost stops being able to read the account as soon as its short-lived
 * access token expires. The page says so, because "revoke" alone does not.
 */

import { useState } from 'react'

import { ApiError, api } from '../api/client'
import type { Device } from '../api/types'
import { dateTime, relative } from '../components/format'
import { Badge, Button, Empty, Failed, Loading, Panel, Table } from '../components/ui'
import { useAsync } from '../components/useAsync'

export function Devices() {
  const [includeRevoked, setIncludeRevoked] = useState(false)
  const devices = useAsync(() => api.devices(includeRevoked), [includeRevoked])

  const [working, setWorking] = useState<string | null>(null)
  const [problem, setProblem] = useState<string | null>(null)
  const [confirming, setConfirming] = useState<string | null>(null)

  async function revoke(device: Device) {
    setWorking(device.id)
    setProblem(null)
    try {
      await api.revokeDevice(device.id)
      setConfirming(null)
      devices.reload()
    } catch (cause) {
      setProblem(cause instanceof ApiError ? cause.message : 'could not revoke that device')
    } finally {
      setWorking(null)
    }
  }

  return (
    <div className="space-y-4">
      {problem && (
        <p className="rounded border border-red-900/60 bg-red-950/40 px-4 py-2 text-sm text-red-200" role="alert">
          {problem}
        </p>
      )}

      <Panel
        title="Devices"
        action={
          <label className="flex items-center gap-2 text-xs text-ink-faint">
            <input
              type="checkbox"
              checked={includeRevoked}
              onChange={(e) => setIncludeRevoked(e.target.checked)}
              className="accent-[var(--color-accent)]"
            />
            Show revoked
          </label>
        }
      >
        {devices.loading && !devices.data ? (
          <Loading />
        ) : devices.error ? (
          <Failed error={devices.error} onRetry={devices.reload} />
        ) : !devices.data || devices.data.devices.length === 0 ? (
          <Empty>No devices registered.</Empty>
        ) : (
          <Table
            head={
              <tr>
                <th className="px-4 py-2 font-medium">Name</th>
                <th className="px-4 py-2 font-medium">Platform</th>
                <th className="px-4 py-2 font-medium">Last seen</th>
                <th className="px-4 py-2 font-medium">Registered</th>
                <th className="px-4 py-2 text-right font-medium"> </th>
              </tr>
            }
          >
            {devices.data.devices.map((device) => (
              <tr key={device.id} className="hover:bg-surface-raised/50">
                <td className="px-4 py-2">
                  <span className={device.revoked ? 'text-ink-faint line-through' : 'text-ink'}>
                    {device.device_name}
                  </span>
                  {device.current && (
                    <span className="ml-2">
                      <Badge tone="info">this browser</Badge>
                    </span>
                  )}
                  {device.revoked && (
                    <span className="ml-2">
                      <Badge tone="bad">revoked</Badge>
                    </span>
                  )}
                </td>
                <td className="px-4 py-2 text-ink-dim">{device.platform}</td>
                <td className="px-4 py-2 text-ink-faint">
                  {device.last_seen_at ? (
                    <span title={dateTime(device.last_seen_at)}>{relative(device.last_seen_at)}</span>
                  ) : (
                    // Last-seen is stamped when a device refreshes its
                    // token, so a brand new one has genuinely not been
                    // seen since it registered.
                    <span className="text-ink-faint/60">not since registering</span>
                  )}
                </td>
                <td className="px-4 py-2 text-ink-faint" title={dateTime(device.created_at)}>
                  {relative(device.created_at)}
                </td>
                <td className="px-4 py-2 text-right">
                  {!device.revoked &&
                    (confirming === device.id ? (
                      <span className="inline-flex gap-2">
                        <Button
                          variant="danger"
                          onClick={() => void revoke(device)}
                          disabled={working !== null}
                        >
                          {working === device.id ? 'Revoking…' : 'Confirm'}
                        </Button>
                        <Button onClick={() => setConfirming(null)}>Cancel</Button>
                      </span>
                    ) : (
                      <Button variant="danger" onClick={() => setConfirming(device.id)}>
                        Revoke
                      </Button>
                    ))}
                </td>
              </tr>
            ))}
          </Table>
        )}
      </Panel>

      <p className="px-1 text-xs text-ink-faint">
        Revoking a device burns its refresh token chain. It cannot obtain a new access token, and
        the one it holds expires within minutes. Files it already synchronized stay on that
        machine — revoking ends its access to the account, not its copy of your data.
      </p>
    </div>
  )
}
