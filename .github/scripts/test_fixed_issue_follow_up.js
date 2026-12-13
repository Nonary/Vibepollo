"use strict";

const assert = require("node:assert/strict");
const { test } = require("node:test");
const { handleFixedLabel, handlePublishedRelease } = require("./fixed_issue_follow_up");

const repo = { owner: "Nonary", repo: "fixture" };
const before = "2026-12-05T01:00:00Z";
const published = "2026-12-05T02:00:00Z";
const after = "2026-12-05T03:00:00Z";
const label = { name: "fixed" };
const labelEvent = { id: 10, event: "labeled", label, created_at: before };
const notice = "<!-- fixed-next-release:v2:10 -->\nPending";
const actions = { login: "github-actions[bot]" };

function fixture({
  issue = {}, release = {}, events = [labelEvent],
  comments = [{ user: actions, body: notice }], recent = [],
} = {}) {
  const current = { number: 1, state: "open", labels: [label], ...issue };
  const publishedRelease = {
    tag_name: "2.0.1", draft: false, published_at: published,
    assets: [{ name: "FixtureSetup.exe", state: "uploaded", size: 123 }],
    ...release,
  };
  const calls = [];
  const github = {
    paginate: (method, params) => method(params),
    rest: {
      repos: {
        getReleaseByTag: async () => ({ data: publishedRelease }),
        listReleases: async () => ({ data: recent.map((fields) => ({ ...publishedRelease, ...fields })) }),
      },
      issues: {
        get: async () => ({ data: current }),
        listForRepo: async () => [current],
        listEvents: async () => events,
        listComments: async () => comments,
        createComment: async (params) => {
          calls.push(params.body);
          comments.push({ user: actions, body: params.body });
        },
        update: async (params) => {
          calls.push(params);
          current.state = params.state;
        },
      },
    },
  };
  return { github, calls, comments, events, current };
}

function labeled(github) {
  return handleFixedLabel({
    github,
    context: { eventName: "issues", repo, payload: {
      action: "labeled", issue: { number: 1, state: "open" }, label,
    } },
  });
}

function publishedRelease(github, eventName = "release") {
  return handlePublishedRelease({
    github,
    context: { eventName, repo, payload: {
      release: { tag_name: "2.0.1" },
      client_payload: { tag_name: "2.0.1", published_at: after },
    } },
  });
}

test("posts the fixed notice once, and keeps the issue open", async () => {
  const { github, calls, current } = fixture({ comments: [liveUserNotice()] });
  assert.equal(await labeled(github), true);
  assert.equal(await labeled(github), false);
  assert.equal(calls.length, 1);
  assert.match(calls[0], /has been fixed.*close it when the next release is available.*download link/);
  assert.equal(current.state, "open");
});

function liveUserNotice() {
  return { user: { login: "reporter" }, body: notice };
}

test("posts the release link first, invites replies or reopening, then closes as completed", async () => {
  const { github, calls } = fixture();
  assert.equal(await publishedRelease(github), 1);
  assert.match(calls[0], /https:\/\/github.com\/Nonary\/fixture\/releases\/tag\/2\.0\.1/);
  assert.match(calls[0], /reopen the issue if you can or reply here/);
  assert.deepEqual(calls[1], { ...repo, issue_number: 1, state: "closed", state_reason: "completed" });
  assert.equal(await publishedRelease(github, "repository_dispatch"), 0);
  assert.equal(calls.length, 2);
});

test("can close on a published prerelease delivered through repository_dispatch", async () => {
  const { github } = fixture({ release: { prerelease: true } });
  assert.equal(await publishedRelease(github, "repository_dispatch"), 1);
});

test("a queued label job catches up with the first build published while it waited", async () => {
  const { github, calls, current } = fixture({
    comments: [],
    recent: [{ tag_name: "2.0.2", published_at: after }, {}],
  });
  assert.equal(await publishedRelease(github), 0);
  assert.equal(await labeled(github), true);
  assert.equal(current.state, "closed");
  assert.match(calls[1], /releases\/tag\/2\.0\.1/);
});

test("leaves stale labels, late labels, reopened issues, and pull requests alone", async () => {
  for (const opts of [
    { comments: [] },
    { comments: [liveUserNotice()] },
    { issue: { labels: [] } },
    { issue: { pull_request: {} } },
    { events: [{ ...labelEvent, created_at: after }] },
    { events: [{ ...labelEvent, event: "unlabeled" }] },
    { events: [labelEvent, { id: 12, event: "reopened", created_at: before }] },
    { events: [labelEvent, { ...labelEvent, id: 12 }] },
  ]) {
    const { github, calls } = fixture(opts);
    assert.equal(await publishedRelease(github), 0);
    assert.deepEqual(calls, []);
  }
});

test("an explicitly relabeled issue can enter a new release cycle after reopening", async () => {
  const { github, calls } = fixture({
    events: [labelEvent, { event: "reopened" }, { ...labelEvent, id: 11 }],
  });
  assert.equal(await labeled(github), true);
  assert.match(calls[0], /fixed-next-release:v2:11/);
  assert.equal(await publishedRelease(github), 1);
});

test("checks release status and downloadable packages rather than trusting the event", async () => {
  for (const release of [
    { draft: true },
    { published_at: null },
    { tag_name: "different-tag" },
    { assets: [] },
    { assets: [{ name: "Symbols.7z", state: "uploaded", size: 100 }] },
    { assets: [{ name: "Setup.exe", state: "starter", size: 0 }] },
  ]) {
    const { github, calls } = fixture({ release });
    assert.equal(await publishedRelease(github, "repository_dispatch"), 0);
    assert.deepEqual(calls, []);
  }
});

test("a retry after a failed close reuses the existing release comment", async () => {
  const { github, calls } = fixture();
  const update = github.rest.issues.update;
  github.rest.issues.update = async () => { throw new Error("close failed"); };
  await assert.rejects(publishedRelease(github), /close failed/);
  github.rest.issues.update = update;
  assert.equal(await publishedRelease(github), 1);
  assert.equal(calls.length, 2);
});

test("leaves the issue open if its label changes during release follow-up", async () => {
  const { github, current } = fixture();
  const create = github.rest.issues.createComment;
  github.rest.issues.createComment = async (params) => {
    await create(params);
    current.labels = [];
  };
  assert.equal(await publishedRelease(github), 0);
  assert.equal(current.state, "open");
});
