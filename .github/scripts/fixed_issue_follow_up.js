"use strict";

const BOT = "github-actions[bot]";
const INSTALLABLE_ASSET = /\.(?:exe|msi|dmg|appimage|flatpak|deb|rpm|pkg\.tar\.(?:zst|xz))$/i;

function isOpenFixed(issue) {
  return issue.state === "open" && !issue.pull_request &&
    issue.labels.some((label) => label.name === "fixed");
}

async function activeLabelEvent(github, params) {
  const { data: issue } = await github.rest.issues.get(params);
  if (!isOpenFixed(issue)) return null;

  // Issue events arrive in timeline order. A reopen invalidates the old label
  // cycle, so a recurring report stays open until it is explicitly marked again.
  const events = await github.paginate(github.rest.issues.listEvents, { ...params, per_page: 100 });
  const last = events.findLast(({ event, label }) => event === "reopened" ||
    (label?.name === "fixed" && (event === "labeled" || event === "unlabeled")));
  return last?.event === "labeled" ? last : null;
}

function hasBotMarker(comments, marker) {
  return comments.some(({ user, body }) => user?.login === BOT && body?.startsWith(marker + "\n"));
}

function listComments(github, params) {
  return github.paginate(github.rest.issues.listComments, { ...params, per_page: 100 });
}

function noticeMarker(event) {
  return `<!-- fixed-next-release:v2:${event.id} -->`;
}

async function handleFixedLabel({ github, context }) {
  const issue = context.payload.issue;
  if (context.payload.action !== "labeled" || context.payload.label?.name !== "fixed" ||
      issue?.state !== "open" || issue.pull_request) return false;

  const params = { ...context.repo, issue_number: issue.number };
  const event = await activeLabelEvent(github, params);
  if (!event) return false;

  const comments = await listComments(github, params);
  const marker = noticeMarker(event);
  const posted = !hasBotMarker(comments, marker);
  if (posted) {
    await github.rest.issues.createComment({
      ...params,
      body: `${marker}\nThis issue has been fixed. We’ll close it when the next release is available and post a download link here.`,
    });
  }

  // The release job can run before a queued label event has posted its notice.
  // Catch up against releases published since this particular label was added.
  const { data: recentReleases } = await github.rest.repos.listReleases({
    ...context.repo, per_page: 30,
  });
  const release = recentReleases.filter((candidate) =>
    isPublishedBuild(candidate) && Date.parse(event.created_at) < Date.parse(candidate.published_at),
  ).sort((a, b) => Date.parse(a.published_at) - Date.parse(b.published_at))[0];
  if (release) await closeFixedIssue(github, params, event, release);
  return posted;
}

function isPublishedBuild(release) {
  return release.draft === false && Number.isFinite(Date.parse(release.published_at)) &&
    release.assets?.some((asset) => asset.state === "uploaded" && asset.size > 0 &&
      INSTALLABLE_ASSET.test(asset.name));
}

async function getPublishedRelease({ github, repository, tag }) {
  if (typeof tag !== "string" || !tag) return null;
  try {
    const { data: release } = await github.rest.repos.getReleaseByTag({ ...repository, tag });
    return release.tag_name === tag && isPublishedBuild(release) ? release : null;
  } catch (error) {
    if (error.status === 404) return null;
    throw error;
  }
}

async function closeFixedIssue(github, params, event, release) {
  if ((await activeLabelEvent(github, params))?.id !== event.id) return false;
  const comments = await listComments(github, params);
  if (!hasBotMarker(comments, noticeMarker(event))) return false;

  const marker = `<!-- fixed-release-follow-up:v2:${event.id} -->`;
  if (!hasBotMarker(comments, marker)) {
    const { owner, repo } = params;
    const url = `https://github.com/${owner}/${repo}/releases/tag/${encodeURIComponent(release.tag_name)}`;
    await github.rest.issues.createComment({
      ...params,
      body: `${marker}\nThe fix is available in the [published build](${url}). We’re closing this issue now. If the problem still occurs after trying that build, reopen the issue if you can or reply here with what you’re seeing, and we’ll investigate again.`,
    });
  }
  if ((await activeLabelEvent(github, params))?.id !== event.id) return false;
  await github.rest.issues.update({ ...params, state: "closed", state_reason: "completed" });
  return true;
}

async function handlePublishedRelease({ github, context }) {
  const repository = context.repo;
  // The event selects a tag. The release API supplies the actual publication
  // time and assets, including for the dispatch sent by the nightly publisher.
  const tag = context.eventName === "release"
    ? context.payload.release?.tag_name
    : context.payload.client_payload?.tag_name;
  const release = await getPublishedRelease({ github, repository, tag });
  if (!release) return 0;

  const issues = await github.paginate(github.rest.issues.listForRepo, {
    ...repository,
    state: "open",
    labels: "fixed",
    per_page: 100,
  });
  let closed = 0;
  for (const issue of issues.filter(isOpenFixed)) {
    const params = { ...repository, issue_number: issue.number };
    const event = await activeLabelEvent(github, params);
    if (!event || !(Date.parse(event.created_at) < Date.parse(release.published_at))) continue;

    // Older labels meant "candidate" in some repositories. The current bot
    // notice records that this label was applied under the release-close policy.
    if (await closeFixedIssue(github, params, event, release)) closed += 1;
  }
  return closed;
}

module.exports = { handleFixedLabel, handlePublishedRelease };

/* Older tags run a release workflow that loads these exports from master. */
module.exports.releaseFromContext = (context) =>
  context.eventName === "release" ? context.payload.release : context.payload.client_payload;

module.exports.isPublishedDaily = (release) =>
  release?.draft === false && release.prerelease === true &&
  Number.isFinite(Date.parse(release.published_at));

module.exports.handleDailyReleaseFollowUp = ({ github, owner, repo, release }) =>
  handlePublishedRelease({
    github,
    context: { eventName: "release", repo: { owner, repo }, payload: { release } },
  });
