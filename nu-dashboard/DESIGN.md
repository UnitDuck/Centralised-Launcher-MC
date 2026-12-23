# NU Student Dashboard Design

The first release is a private, Moodle-only web dashboard for one student. It shows what is due, what has been submitted, and what grades have been posted. It also alerts the student when an assignment or gradebook change appears in Moodle.

## First-release features

| Feature | Behavior |
| --- | --- |
| Moodle connection | Connect one student account through an NU-approved service. Show whether the connection works and when it needs attention. |
| Home | Show upcoming deadlines, overdue work confirmed as unsubmitted, and recently posted or revised grades. |
| Courses and assignments | List enrolled courses. Show each assignment's title, deadline, and submission status when available. Link back to the official course and activity pages. |
| Grades | Show published grades, maximum scores, and course totals when Moodle provides them. Keep a blank grade distinct from zero. |
| Sync | Import on connection, offer manual refresh, and sync hourly from 9:00 AM through 6:00 PM local time. Show the last successful sync, the next check, and any stale data. |
| Alerts | Send one email and one private message per sync with changes, grouped by course. |
| Exam watch | Check a selected course's gradebook every 10 minutes during a student-selected window. Show the watch status and let the student stop it. |

## Application and storage

Use one private repo named `nu-dashboard`. Build the frontend with React and the Next.js App Router. Use TypeScript on both sides, with Drizzle and SQLite for storage. Next.js renders pages from SQLite and handles connection settings and manual refresh. A scheduled TypeScript command calls the same sync logic as the web app.

| Location | Responsibility |
| --- | --- |
| `app/` | Dashboard, course pages, settings, and authenticated refresh and watch actions. |
| `src/server/integrations/moodle/` | Authorized Moodle calls, response validation, and conversion to the dashboard's data model. |
| `src/server/sync/` | Scheduling rules, snapshot comparison, and recording changes. |
| `src/server/notifications/` | Message formatting, email and private-message delivery, and retries. |
| `src/server/db/` and `drizzle/` | Schema, queries, and migrations. |
| `scripts/` | Scheduled sync entry point. |

Store courses, assignments, and visible grade items using their Moodle IDs. Keep last-success status for each source or course, exam-watch settings, and an alert queue with a delivery record per channel. Store timestamps in UTC and use the dashboard's configured time zone for display and scheduling. Keep Moodle tokens, delivery credentials, and student data out of the repo and logs.

## Moodle access and visibility

Confirm which approved web-service functions NU enables for student accounts. The integration needs student-visible enrollments, assignments, submission status, and gradebook entries. Verify which gradebook fields are returned, especially categories and weights. Report only changes to fields the student account can read. If a complete gradebook snapshot no longer shows an item, describe it as no longer visible. [Moodle web services](https://docs.moodle.org/503/en/Using_web_services) · [Moodle student grade report](https://docs.moodle.org/503/en/User_report)

If NU only offers calendar export, use `.ics` for deadlines and link back to Moodle. Treat the deadline view as a partial release until supported access for grades and the other missing fields is available. [Moodle calendar export](https://docs.moodle.org/503/en/Calendar_export)

## Sync and exam watches

- **Normal sync.** Refresh all courses at the top of each hour, including 9:00 AM and 6:00 PM, in the configured local time zone. Manual refresh is available at any time.
- **Exam watch.** Choose a course, optionally select a currently ungraded item, and set a start and end time. Check the course gradebook every 10 minutes during the watch within the normal daytime hours. Stop a targeted watch when its grade first becomes visible. A course-wide watch runs until it expires or the student stops it.
- **Scheduling.** Run a host scheduler every 10 minutes and let the sync command decide what is due. When a full sync and a watch coincide, fetch the watched gradebook once. Record completed slots so restarts can resume from the current schedule without replaying every missed check. Prevent manual and scheduled syncs from writing overlapping results for the same account.
- **Failures.** Apply request timeouts and respect Moodle's rate limits. Only replace a snapshot after a complete, validated fetch for that scope. Preserve the last good data after a failed fetch. A failed gradebook fetch for one course can leave that course stale while other courses update successfully.

## Change detection and delivery

The first successful snapshot for a course or feed establishes a baseline. Compare later snapshots by stable Moodle IDs and meaningful fields. Ignore differences in formatting or response ordering.

| Change | Trigger |
| --- | --- |
| New assignment | An assignment ID appears in a previously synced scope. |
| Grade posted or revised | A grade becomes visible or a published value changes. A transition from blank to zero counts. |
| Gradebook structure changed | A visible item appears, disappears, is renamed, moves category, or changes its maximum points or weighting where reliable fields are available. |

Save the new snapshot and alert batch in one SQLite transaction. Group related changes to the same grade item in the message. Deliver the batch to email and the chosen messaging channel, tracking delivery separately so a failed channel can retry on its own. An alert can say **“Calculus II · Midterm grade posted”** and link to the dashboard. Display the actual score inside the private dashboard.

Use an email provider and one opt-in private messaging channel. Telegram is the proposed first option if the student uses it. The student starts a private bot chat before the app can send messages there. [Telegram bot documentation](https://core.telegram.org/bots)

## Deployment

Develop locally. For daily use, run one Next.js container on an always-on host, mount persistent storage for SQLite, and run the scheduled command against the same database. Use Tailscale Serve for private access across devices. If hosting on a public endpoint, require an authenticated, allowlisted account for dashboard pages and actions. Back up the database to private storage and verify that it can be restored. Friends can run separate copies from the same repo. [Next.js deployment](https://nextjs.org/docs/app/getting-started/deploying) · [Tailscale private hosting](https://tailscale.com/docs/solutions/host-private-server-docker)

See [ROADMAP.md](ROADMAP.md) for implementation order and completion checks.
