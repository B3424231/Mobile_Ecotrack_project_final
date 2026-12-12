# EcoTrack for Android

EcoTrack is a hybrid campus air-conditioning management system. Maintenance technicians use Android to access assigned locations and equipment, receive alerts and submit progress and evidence. Facilities administrators perform campus administration and review on Windows.

- [Landing page, Android APK and user manual](https://ecotrack-webpage.vercel.app/)
- [Windows source, Flask backend, local SQLite and desktop migrations](https://github.com/B3424231/Desktop_Ecotrack_project_final)

## Features

| Module | Technician workflow |
| --- | --- |
| Account and profile | Activate an administrator-created account with the temporary email code and set a permanent password before signing in. Recover an account by email, manage profile settings and sign out. |
| Dashboard and equipment | Review assigned locations and AC equipment. Check controller connectivity and measured telemetry. Use available controls, scheduling or controller setup only when allowed by the assigned permissions and supported hardware. |
| Monitoring | Review Daily Logs and available runtime, energy and cost summaries. Missing measurements remain unavailable. |
| Notifications | Receive assigned alerts while the app is in use, view and update read/unread state, and open related maintenance records. Android push requires the app's notification permission and a configured push backend. |
| Maintenance and repairs | Open an assignment, complete its checklist, attach evidence as required, submit an update or repair, and review the administrator's decision. Shared records appear in Windows. |
| Campus administration | The Windows app handles administrator registration, technician provisioning, campus-wide assignments, reviews and authorized Activity Logs. |

## Build and run

The Android release uses Expo SDK 57, React Native 0.86, TypeScript, Expo Router and Supabase. Use Node.js 24 with npm, and the Android toolchain described in the [Expo SDK 57 reference](https://docs.expo.dev/versions/v57.0.0/). A physical Android device is needed to exercise Bluetooth, Wi-Fi provisioning and a real controller. The existing version 1.0.0 build 3 APK declares Android 7.0 (API 24) as its minimum.

```powershell
npm ci
if (-not (Test-Path .env)) { Copy-Item .env.example .env }
npm run typecheck
npm start
```

Set `EXPO_PUBLIC_SUPABASE_URL` and `EXPO_PUBLIC_SUPABASE_ANON_KEY` for the intended Supabase project. Use only the browser/mobile-safe publishable or anon key in `EXPO_PUBLIC_*` values. Native controller and push workflows require a development build or signed APK. With the native toolchain configured, run `npm run android`. For a signed hosted build, install the project-approved EAS CLI, authenticate to the authorized Expo project, and run `eas build --platform android --profile production`. Provide the approved Firebase Android client configuration locally as `google-services.json` and use the matching project signing and push credentials through EAS. Keep local signing files, service-role keys and Firebase server credentials out of source control.

## Shared backend

The [Supabase setup guide](supabase/README.md) documents the required baseline, migrations, native push, Auth, Storage, and integration checks. Review and apply migrations in an isolated project first. Use the [Edge Functions](supabase/functions), [migrations](supabase/migrations), and [branded email templates](supabase/templates). Configure an approved SMTP sender on a verified domain and check actual email delivery. The Android app uses authenticated Supabase and does not read the desktop SQLite file.

Run `npm run test:backend`, `npm run test:database`, and `npm run typecheck` for the automated checks. Test push delivery, activation, and equipment behavior on a real device with dedicated test accounts before distributing a new APK.

## Team

Rey O. Solamillo, Christian Lord V. Estorba, and June Russell N. Patris.
