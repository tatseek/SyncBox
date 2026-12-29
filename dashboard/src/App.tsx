/**
 * The shell: navigation, and the gate between signed-in and not.
 */

import { NavLink, Navigate, Route, Routes } from 'react-router-dom'

import { useAuth } from './auth/AuthContext'
import { Loading } from './components/ui'
import { Activity } from './pages/Activity'
import { Devices } from './pages/Devices'
import { Files } from './pages/Files'
import { Login } from './pages/Login'
import { Overview } from './pages/Overview'
import { Settings } from './pages/Settings'
import { Versions } from './pages/Versions'

const pages = [
  { to: '/', label: 'Overview', end: true },
  { to: '/files', label: 'Files', end: false },
  { to: '/activity', label: 'Activity', end: false },
  { to: '/devices', label: 'Devices', end: false },
  { to: '/settings', label: 'Settings', end: false },
]

export function App() {
  const { session, resuming } = useAuth()

  // Until the stored refresh token has been tried, showing the login page
  // would flash it at someone who is already signed in and then replace it.
  if (resuming) {
    return (
      <div className="flex min-h-full items-center justify-center">
        <Loading label="Restoring your session" />
      </div>
    )
  }

  if (!session) return <Login />

  return (
    <div className="min-h-full">
      <header className="border-b border-edge bg-surface">
        <div className="mx-auto flex max-w-6xl items-center gap-6 px-6 py-3">
          <span className="text-sm font-semibold tracking-tight text-ink">SyncBox</span>
          <nav className="flex gap-1">
            {pages.map((page) => (
              <NavLink
                key={page.to}
                to={page.to}
                end={page.end}
                className={({ isActive }) =>
                  `rounded px-3 py-1.5 text-sm transition-colors ${
                    isActive ? 'bg-surface-raised text-ink' : 'text-ink-faint hover:text-ink-dim'
                  }`
                }
              >
                {page.label}
              </NavLink>
            ))}
          </nav>
        </div>
      </header>

      <main className="mx-auto max-w-6xl px-6 py-6">
        <Routes>
          <Route path="/" element={<Overview />} />
          <Route path="/files" element={<Files />} />
          <Route path="/files/:fileId" element={<Versions />} />
          <Route path="/activity" element={<Activity />} />
          <Route path="/devices" element={<Devices />} />
          <Route path="/settings" element={<Settings />} />
          <Route path="*" element={<Navigate to="/" replace />} />
        </Routes>
      </main>
    </div>
  )
}
