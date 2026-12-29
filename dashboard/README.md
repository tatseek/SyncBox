# SyncBox dashboard

A browser interface for observing one SyncBox account: storage and sync
status, files and their version history, devices, activity, and the errors
clients report.

React 19, TypeScript and Tailwind 4, built with Vite. It is a supporting
interface, not a second client: folder watching and synchronization stay in
the C++ client (spec 20).

## Running it

The server must be up and migrated first. From the repository root:

```powershell
. .\scripts\dev-shell.ps1
.\build\windows-release\bin\syncbox-server.exe --database-url $env:DATABASE_URL --migrations .\migrations migrate
.\build\windows-release\bin\syncbox-server.exe --port 8080 --storage .\storage --database-url $env:DATABASE_URL
```

Then, in a second shell:

```powershell
cd dashboard
npm install
npm run dev
```

Open <http://localhost:5173>. Create an account, or sign in with one the
client already uses — the dashboard registers itself as a device named
`dashboard`, so it appears on the devices page alongside your computers and
can be revoked the same way.

The dev server proxies `/api` to `http://127.0.0.1:8080`, so the browser
sees a single origin and no CORS is involved. Point it elsewhere with
`SYNCBOX_API`:

```powershell
$env:SYNCBOX_API = "http://127.0.0.1:8099"; npm run dev
```

That changes the proxy target, which still keeps one origin. If instead you
serve this app from somewhere the proxy cannot reach the API from, the
server needs to be told which origin to trust:

```powershell
syncbox-server --allow-origin http://localhost:5173
```

Without that flag the server sends no `Access-Control-Allow-Origin` at all
and the browser blocks every call. The flag is repeatable, matched exactly,
and never accepts `*`: the API returns an account's whole file index.

## Commands

| Command | What it does |
|---|---|
| `npm run dev` | Dev server on port 5173, with the `/api` proxy. |
| `npm run build` | Type-check, then build to `dist/`. |
| `npm run preview` | Serve the built output. No proxy — needs `--allow-origin`. |
| `npm run lint` | Type-check only. |

## Pages

| Route | What it shows |
|---|---|
| `/` | Storage, file and device totals, deduplication saving, recent activity, and a banner when anything is failing. |
| `/files` | Every active path in a folder, filterable. |
| `/files/:fileId` | Version history, with restore. |
| `/activity` | The change feed across folders, paged. |
| `/devices` | Registered devices, last seen, and revocation. |
| `/settings` | Reported errors, how synchronization behaves, and sign out. |

## Notes on behaviour worth knowing

**Restore appends.** Restoring an old version creates a new version
carrying that content; nothing is deleted, and the versions in between
stay. No bytes transfer — the content is already stored. Every device picks
it up as an ordinary update on its next pass.

**Errors deduplicate.** A device retrying a failing operation bumps a count
rather than adding rows, so one stuck file cannot bury the rest. Dismissing
an error closes it for good; if the same thing fails again it opens a fresh
row with a fresh count.

**Last-seen lags.** It is stamped when a device refreshes its token, not on
every sync, so a working machine can show an older last-seen than its
activity suggests. The activity page is the accurate answer.

**Sessions survive a reload** but not a sign-out elsewhere. The access
token is held in memory only; the refresh token is in `localStorage` and is
what restores the session. Revoking this browser on the devices page ends
it within minutes.
