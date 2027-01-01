// SPDX-License-Identifier: GPL-3.0-or-later

// Starts runs again that wait for a Mac to build what main has kept since (mac-retry.yml).
// apk.yml and test.yml look for kept parts once, as they start: a run that looked before main
// kept them goes on waiting for a Mac it no longer needs, or has failed because GitHub gave it
// none. Only all of the run looks again.
const WORKFLOWS = ['apk.yml', 'test.yml'];
// The job that waits for a Mac, the one that looked for what it makes, and the key's start.
const MAC_JOBS = {
    ios: { looked: 'ios-kept', prefix: 'ios-xcode-' },
    'guest-build': { looked: 'guest-kept', prefix: 'guest-xcode-' },
};
const MAX_ATTEMPTS = 6;
// Of the failed runs only the last day's: main keeps its last few parts alone (cache-prune.cjs).
const FAILED_MS = 24 * 60 * 60 * 1000;
const POLL_MS = 5 * 1000;
const POLLS = 36;

// The key a job looked for is in no answer of the API, but in its log, which can be read while
// the run goes on. A pull request may write there what it likes: it can only name a key main has,
// and gets its own run started again, MAX_ATTEMPTS times at most.
function keyFromLog(log, prefix) {
    const keys = String(log).match(/\b(?:ios|guest)-xcode-[0-9.]+-[0-9a-f]{64}\b/g) ?? [];
    return keys.filter(key => key.startsWith(prefix)).at(-1) ?? null;
}

// The Mac job of a run that no Mac has taken, with the job that looked for its parts. A job
// GitHub gives up is cancelled, and its run a failure (one a person cancelled is not).
function waitingJob(jobs) {
    for (const [name, { looked, prefix }] of Object.entries(MAC_JOBS)) {
        const mac = jobs.find(job => job.name === name && (job.status === 'queued' || job.conclusion === 'cancelled'));
        const look = jobs.find(job => job.name === looked && job.conclusion === 'success');
        if (mac && look) return { name, lookId: look.id, prefix };
    }
    return null;
}

async function rerunWaiting({
    github, context, core, dryRun = false, sleep = ms => new Promise(done => setTimeout(done, ms)),
}) {
    const { owner, repo } = context.repo;
    const defaultBranch = context.payload?.repository?.default_branch || 'main';
    const actions = github.rest.actions;

    const pulls = await github.paginate(github.rest.pulls.list, { owner, repo, state: 'open', per_page: 100 });
    const openHeads = new Set(pulls.map(pull => pull.head.sha));

    // Open pull requests' last commits and releases' tags. Not main's own: started again it would
    // take the place of a newer one that waits.
    const waitingRuns = async workflow => {
        const runs = new Map();
        // Queued where all but the Mac's job has ended, in progress before.
        for (const status of ['queued', 'in_progress', 'failure']) {
            const created = status === 'failure' ? { created: `>=${new Date(Date.now() - FAILED_MS).toISOString()}` } : {};
            const { data } = await actions.listWorkflowRuns({ owner, repo, workflow_id: workflow, status, per_page: 100, ...created });
            for (const run of data.workflow_runs) runs.set(run.id, run);
        }
        return [...runs.values()].filter(run => run.run_attempt < MAX_ATTEMPTS
            && (run.event === 'pull_request' ? openHeads.has(run.head_sha)
                : run.event === 'push' && /^v\d/.test(run.head_branch)));
    };

    const keptOnMain = new Map();
    const isKept = async key => {
        if (!keptOnMain.has(key)) {
            const { data } = await actions.getActionsCacheList({ owner, repo, ref: `refs/heads/${defaultBranch}`, key });
            keptOnMain.set(key, data.actions_caches.some(cache => cache.key === key));
        }
        return keptOnMain.get(key);
    };

    // A push since has a run of its own, which this one, started again, would end.
    const isNewest = async (workflow, run) => {
        const { data } = await actions.listWorkflowRuns({
            owner, repo, workflow_id: workflow, branch: run.head_branch, event: run.event, per_page: 100,
        });
        const newest = data.workflow_runs.find(other => other.head_repository?.id === run.head_repository?.id);
        return !newest || newest.id === run.id;
    };

    // Only a run that has ended can be started again.
    const end = async run => {
        try {
            await actions.cancelWorkflowRun({ owner, repo, run_id: run.id });
        } catch (err) {
            if (err.status !== 409) throw err;
            core.info(`run ${run.id} has ended by itself`);
            return false;
        }
        let now = null;
        for (let i = 0; i < POLLS && now?.status !== 'completed'; i += 1) {
            await sleep(POLL_MS);
            now = (await actions.getWorkflowRun({ owner, repo, run_id: run.id })).data;
        }
        if (now?.status !== 'completed') throw new Error('cancelled, but has not ended: start it again by hand');
        if (now.conclusion !== 'cancelled') core.info(`run ${run.id} has ended by itself: ${now.conclusion}`);
        return now.conclusion === 'cancelled';
    };

    const restart = async (workflow, run) => {
        if (run.status !== 'completed' && !await end(run)) return false;
        if (!await isNewest(workflow, run)) {
            core.info(`run ${run.id}: a newer push has its own run`);
            return false;
        }
        await actions.reRunWorkflow({ owner, repo, run_id: run.id });
        return true;
    };

    const restarted = [];
    const failed = [];
    for (const workflow of WORKFLOWS) {
        for (const run of await waitingRuns(workflow)) {
            const what = `${workflow}: run ${run.id} (${run.head_branch}, attempt ${run.run_attempt})`;
            try {
                const { data } = await actions.listJobsForWorkflowRun({ owner, repo, run_id: run.id, per_page: 100 });
                const job = waitingJob(data.jobs);
                if (!job) continue;
                const log = await actions.downloadJobLogsForWorkflowRun({ owner, repo, job_id: job.lookId });
                const key = keyFromLog(log.data, job.prefix);
                if (!key || !await isKept(key)) {
                    core.info(`${what}: ${job.name} needs a Mac: ${key ?? 'no key in the log'}`);
                    continue;
                }
                if (dryRun) {
                    core.info(`[dry-run] ${what}: main has kept ${key}`);
                } else if (await restart(workflow, run)) {
                    core.notice(`${what}: main has kept ${key}: started again`);
                } else {
                    continue;
                }
                restarted.push(run.id);
            } catch (err) {
                failed.push(run.id);
                core.error(`${what}: ${err.message || err}`);
            }
        }
    }
    if (failed.length) core.setFailed(`${failed.length} run(s) failed to be looked at or started again: ${failed.join(', ')}`);
    return { restarted, failed };
}

module.exports = { keyFromLog, waitingJob, rerunWaiting, MAX_ATTEMPTS };
