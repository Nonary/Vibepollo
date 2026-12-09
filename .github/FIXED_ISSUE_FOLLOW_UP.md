# Fixed issue follow-up

Apply `fixed` when the fix is included in the source and dependencies shipping in the next public build. The bot posts that the issue is fixed and remains open until that build is available.

When a stable release or prerelease with an installable package is published, the bot posts the download link and closes the issue as completed. Reporters can reply or reopen the issue if the problem persists. A reopened issue stays open until a maintainer removes and reapplies `fixed` for a new fix.

Issues labeled before this policy stay open until a maintainer rechecks them and removes and reapplies the label. This keeps old candidate fixes from being closed by a release the maintainer did not expect them to ship in.
