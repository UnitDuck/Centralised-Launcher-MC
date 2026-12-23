# NU Student Dashboard Roadmap

The first release covers Moodle courses, assignments, grades, automatic sync, and alerts for one student. Follow the [design](DESIGN.md) for behavior and deployment decisions.

## 1. Verify NU Moodle access

- [ ] Confirm whether NU provides an approved student web service and how to obtain access. Use your own student account to verify enrollments, assignment deadlines, submission status, visible grades, and gradebook metadata. Note which fields are available and whether there are polling limits.
- [ ] Capture small anonymized examples for development. Include an ungraded item, a zero, a released grade, and any exposed category or weighting fields. If calendar export is the only supported source, ship deadlines as an initial milestone and track the unavailable features as blocked.

## 2. Set up the app and database

- [ ] Create one Next.js App Router project with React and TypeScript. Set up Drizzle, SQLite, migrations, and a configurable database path. Keep secrets and the local database out of version control.
- [ ] Add tables for courses, assignments, grade items, sync status, watches, alert batches, and deliveries. Use Moodle IDs to update existing records across syncs. Add development data that can run without hitting Moodle.

## 3. Build the manual sync and dashboard

- [ ] Add Moodle connection settings, an initial import, and **Refresh now**. Validate each response and save only complete results for that course or feed. Show the last successful sync and mark stale data if a later refresh fails.
- [ ] Build the home page and course pages. Show upcoming and overdue assignments, submission status, recent grades, and Moodle links. Sort deadlines by date and display them in the selected time zone. Verify that zero, a blank grade, and unknown submission status each display correctly.

## 4. Detect changes and record alert batches

- [ ] Compare each refresh against its last successful snapshot. Detect new assignments, grades posted or revised, and visible gradebook changes such as an item being added, removed from view, or renamed. Use the first fetch of each scope as the baseline.
- [ ] Commit each new snapshot and its pending alerts in one transaction. Verify that identical data, reordered responses, and failed or incomplete fetches produce no alerts. Check that a blank grade becoming zero produces a grade alert.

## 5. Deliver email and private messages

- [ ] Configure an email provider and pair one private messaging destination. Use Telegram if it is the chosen channel. Add a test-send action so the student can verify both destinations before enabling alerts.
- [ ] Send one grouped message per changed sync to each channel. Link to the dashboard and keep score values inside it. Track success and retry timing per channel. Verify that a failed chat delivery can retry after email succeeds without resending the email.

## 6. Enable hourly automatic sync

- [ ] Add a scheduled command that reuses the manual sync service. Run it every 10 minutes from the host scheduler and perform full syncs only in due hourly slots, from 9:00 AM through 6:00 PM local time. Persist the completed slot and process pending deliveries on scheduled runs.
- [ ] Prevent overlapping syncs for the same account and show the next scheduled check. Verify the first and last hourly slots, a restart, a failed fetch, and a manual refresh that overlaps a scheduled check.

## 7. Add exam watches

- [ ] Let the student choose a course, an optional ungraded item, and a start and end time. Show the next check and an option to stop the watch.
- [ ] Poll only the watched course's gradebook every 10 minutes within the daytime window. Reuse the full sync's gradebook fetch when both are due. Stop a targeted watch when the grade appears and verify that an unrelated gradebook change leaves the watch active.

## 8. Deploy and run a release check

- [ ] Deploy one app instance with a persistent SQLite volume and a scheduler that runs while the dashboard is closed. Restrict remote access, configure production secrets, and test a database backup and restore.
- [ ] Validate a real Moodle import and scheduled run, plus test-data changes for all three alert triggers. Confirm receipt in both channels, then check that opening the dashboard shows the updated course data and sync status. Verify that the exam watch expires and normal hourly checks resume.
