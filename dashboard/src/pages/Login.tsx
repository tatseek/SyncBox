/**
 * Registration and sign-in (spec 20, page 1).
 *
 * One form with a mode switch rather than two pages: the fields are the
 * same, and the only real difference is which mistake the server reports.
 */

import { useState } from 'react'
import type { FormEvent } from 'react'

import { ApiError } from '../api/client'
import { useAuth } from '../auth/AuthContext'
import { Button } from '../components/ui'

export function Login() {
  const { signIn, signUp } = useAuth()
  const [mode, setMode] = useState<'signin' | 'signup'>('signin')
  const [email, setEmail] = useState('')
  const [password, setPassword] = useState('')
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState<string | null>(null)

  async function submit(event: FormEvent) {
    event.preventDefault()
    setBusy(true)
    setError(null)
    try {
      if (mode === 'signin') await signIn(email, password)
      else await signUp(email, password)
    } catch (cause) {
      // The server's own wording, which distinguishes a password that is
      // too short from one that is simply wrong. Replacing it with a
      // generic message here would lose that.
      setError(cause instanceof ApiError ? cause.message : 'could not reach the server')
    } finally {
      setBusy(false)
    }
  }

  return (
    <main className="flex min-h-full items-center justify-center p-6">
      <div className="w-full max-w-sm">
        <h1 className="text-center text-2xl font-semibold tracking-tight text-ink">SyncBox</h1>
        <p className="mt-1 text-center text-sm text-ink-faint">
          {mode === 'signin' ? 'Sign in to your account' : 'Create an account'}
        </p>

        <form onSubmit={submit} className="mt-8 space-y-4 rounded-lg border border-edge bg-surface p-6">
          <div>
            <label htmlFor="email" className="block text-xs font-medium uppercase tracking-wide text-ink-faint">
              Email
            </label>
            <input
              id="email"
              type="email"
              required
              autoComplete="username"
              value={email}
              onChange={(e) => setEmail(e.target.value)}
              className="mt-1 w-full rounded border border-edge bg-surface-sunken px-3 py-2 text-sm text-ink placeholder:text-ink-faint"
            />
          </div>

          <div>
            <label htmlFor="password" className="block text-xs font-medium uppercase tracking-wide text-ink-faint">
              Password
            </label>
            <input
              id="password"
              type="password"
              required
              autoComplete={mode === 'signin' ? 'current-password' : 'new-password'}
              value={password}
              onChange={(e) => setPassword(e.target.value)}
              className="mt-1 w-full rounded border border-edge bg-surface-sunken px-3 py-2 text-sm text-ink"
            />
          </div>

          {error && (
            <p className="rounded border border-red-900/60 bg-red-950/40 px-3 py-2 text-sm text-red-200" role="alert">
              {error}
            </p>
          )}

          <Button type="submit" variant="primary" disabled={busy}>
            {busy ? 'Working…' : mode === 'signin' ? 'Sign in' : 'Create account'}
          </Button>
        </form>

        <p className="mt-4 text-center text-sm text-ink-faint">
          {mode === 'signin' ? 'No account yet?' : 'Already have one?'}{' '}
          <button
            onClick={() => {
              setMode(mode === 'signin' ? 'signup' : 'signin')
              setError(null)
            }}
            className="text-accent hover:underline"
          >
            {mode === 'signin' ? 'Create one' : 'Sign in'}
          </button>
        </p>

        <p className="mt-6 text-center text-xs text-ink-faint">
          Signing in here registers this browser as a device, so it appears on the devices page
          alongside your computers.
        </p>
      </div>
    </main>
  )
}
