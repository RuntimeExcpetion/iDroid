// SPDX-License-Identifier: GPL-3.0-or-later
const assert = require('node:assert/strict');
const { test } = require('node:test');
const { keyFromLog, waitingJob, rerunWaiting, MAX_ATTEMPTS } = require('./mac-waiting.cjs');

const KEPT = `ios-xcode-27.2-${'a'.repeat(64)}`;
const NOT_KEPT = `ios-xcode-27.2-${'b'.repeat(64)}`;
const GUEST = `guest-xcode-27.2-${'c'.repeat(64)}`;

function run(id, extra = {}) {
    return {
        id,
        status: 'queued',
        event: 'pull_request',
        head_branch: `branch-${id}`,
        head_repository: { id: 1 },
        head_sha: `sha-${id}`,
        run_attempt: 1,
        workflow: 'apk.yml',
        key: KEPT,
        ...extra,
    };
}

function jobsOf(r) {
    const [mac, looked] = r.workflow === 'apk.yml' ? ['ios', 'ios-kept'] : ['guest-build', 'guest-kept'];
    return [
        { id: r.id * 10, name: looked, status: 'completed', conclusion: 'success' },
        { id: r.id * 10 + 1, name: mac, status: r.mac ?? 'queued', conclusion: r.macConclusion ?? null },
    ];
}

// GitHub as far as the script uses it. onCancel says what becomes of a cancelled run.
function fake(runs, { closed = [], onCancel = r => { r.status = 'completed'; r.conclusion = 'cancelled'; } } = {}) {
    const calls = [];
    const byId = id => runs.find(r => r.id === id);
    const actions = {
        listWorkflowRuns: async ({ workflow_id, status, branch, event }) => ({
            data: {
                workflow_runs: runs
                    .filter(r => r.workflow === workflow_id && (!status || r.status === status || r.conclusion === status)
                        && (!branch || r.head_branch === branch) && (!event || r.event === event))
                    .sort((a, b) => b.id - a.id)
                    .map(r => ({ ...r })),
            },
        }),
        listJobsForWorkflowRun: async ({ run_id }) => ({ data: { jobs: jobsOf(byId(run_id)) } }),
        downloadJobLogsForWorkflowRun: async ({ job_id }) => ({
            data: `T   key: ${byId(job_id / 10).key}\nT Cache not found for input keys: ${byId(job_id / 10).key}\n`,
        }),
        getActionsCacheList: async ({ ref, key }) => {
            assert.equal(ref, 'refs/heads/main');
            return { data: { actions_caches: [KEPT, GUEST].filter(k => k.startsWith(key)).map(k => ({ key: k })) } };
        },
        cancelWorkflowRun: async ({ run_id }) => { calls.push(`cancel ${run_id}`); onCancel(byId(run_id)); },
        getWorkflowRun: async ({ run_id }) => ({ data: { ...byId(run_id) } }),
        reRunWorkflow: async ({ run_id }) => { calls.push(`rerun ${run_id}`); },
    };
    const core = { info() {}, notice() {}, error() {}, setFailed(message) { core.failure = message; } };
    return {
        calls,
        core,
        go: options => rerunWaiting({
            github: {
                rest: { actions, pulls: { list: 'pulls' } },
                paginate: async what => {
                    assert.equal(what, 'pulls');
                    return runs.filter(r => r.event === 'pull_request' && !closed.includes(r.id))
                        .map(r => ({ head: { sha: r.head_sha } }));
                },
            },
            context: { repo: { owner: 'o', repo: 'r' }, payload: {} },
            core,
            sleep: async () => {},
            ...options,
        }),
    };
}

test('keyFromLog takes the whole key of its own kind', () => {
    assert.equal(keyFromLog(`x key: ${KEPT}\nCache not found for input keys: ${KEPT}`, 'ios-xcode-'), KEPT);
    assert.equal(keyFromLog(`x key: ${KEPT}`, 'guest-xcode-'), null);
    assert.equal(keyFromLog(`x key: ${KEPT.slice(0, -1)}`, 'ios-xcode-'), null);
    assert.equal(keyFromLog('', 'ios-xcode-'), null);
});

test('waitingJob finds only a Mac job no Mac has taken', () => {
    assert.equal(waitingJob(jobsOf(run(1)))?.name, 'ios');
    assert.equal(waitingJob(jobsOf(run(1, { workflow: 'test.yml' })))?.name, 'guest-build');
    assert.equal(waitingJob(jobsOf(run(1, { mac: 'in_progress' }))), null);
    assert.equal(waitingJob([{ id: 1, name: 'ios-kept', status: 'in_progress', conclusion: null }]), null);
});

test('starts again the runs whose parts main has kept, and no other', async () => {
    const f = fake([
        run(1),
        run(2, { key: NOT_KEPT }),
        run(3, { mac: 'in_progress' }),
        run(4, { event: 'push', head_branch: 'v1.0' }),
        run(5, { workflow: 'test.yml', key: GUEST, status: 'in_progress' }),
        run(6, { run_attempt: MAX_ATTEMPTS }),
    ]);
    const { restarted } = await f.go();
    assert.deepEqual(restarted.sort(), [1, 4, 5]);
    assert.deepEqual([...f.calls].sort(), ['cancel 1', 'cancel 4', 'cancel 5', 'rerun 1', 'rerun 4', 'rerun 5']);
    assert.equal(f.core.failure, undefined);
});

test('leaves main alone, but not a pull request from a branch called main', async () => {
    const f = fake([
        run(1, { event: 'push', head_branch: 'main' }),
        run(2, { event: 'workflow_dispatch', head_branch: 'main' }),
        run(3, { head_branch: 'main', head_repository: { id: 2 } }),
        run(4, { event: 'push', head_branch: 'ci/v2' }),
    ]);
    assert.deepEqual((await f.go()).restarted, [3]);
});

const GAVE_UP = { status: 'completed', conclusion: 'failure', mac: 'completed', macConclusion: 'cancelled' };

test('starts again a run GitHub gave no Mac, without cancelling it', async () => {
    const f = fake([
        run(1, GAVE_UP),
        run(2, { ...GAVE_UP, key: NOT_KEPT }),
        run(3, { ...GAVE_UP, macConclusion: 'failure' }),
        run(4, { ...GAVE_UP, conclusion: 'cancelled' }),
        run(5, { ...GAVE_UP, event: 'push', head_branch: 'v1.0' }),
    ]);
    assert.deepEqual((await f.go()).restarted, [5, 1]);
    assert.deepEqual(f.calls, ['rerun 5', 'rerun 1']);
});

test('leaves closed pull requests, and failed runs since run again, alone', async () => {
    const closed = fake([run(1), run(2, GAVE_UP)], { closed: [1, 2] });
    assert.deepEqual((await closed.go()).restarted, []);
    const again = fake([
        run(1, { ...GAVE_UP, head_branch: 'fix', head_sha: 'same' }),
        run(2, { head_branch: 'fix', head_sha: 'same', status: 'completed', conclusion: 'success', mac: 'completed' }),
    ]);
    assert.deepEqual((await again.go()).restarted, []);
    assert.deepEqual([...closed.calls, ...again.calls], []);
});

test('does not start again a run a newer push has replaced', async () => {
    const runs = [run(1)];
    const f = fake(runs, {
        onCancel: r => {
            r.status = 'completed';
            r.conclusion = 'cancelled';
            runs.push(run(2, { head_branch: r.head_branch, key: NOT_KEPT }));
        },
    });
    assert.deepEqual((await f.go()).restarted, []);
    assert.deepEqual(f.calls, ['cancel 1']);
});

test('another fork with a branch of the same name is no newer push', async () => {
    const f = fake([run(1, { head_branch: 'fix' }), run(2, { head_branch: 'fix', head_repository: { id: 2 }, key: NOT_KEPT })]);
    assert.deepEqual((await f.go()).restarted, [1]);
});

test('a run that ended by itself is not started again', async () => {
    const ended = fake([run(1)], { onCancel: r => { r.status = 'completed'; r.conclusion = 'success'; } });
    assert.deepEqual((await ended.go()).restarted, []);
    const refused = fake([run(1)], { onCancel: () => { throw Object.assign(new Error('ended'), { status: 409 }); } });
    assert.deepEqual((await refused.go()).restarted, []);
    assert.equal(refused.core.failure, undefined);
});

test('a run that does not end is reported, and the others still started again', async () => {
    const f = fake([run(1), run(2)], {
        onCancel: r => { if (r.id === 1) { r.status = 'completed'; r.conclusion = 'cancelled'; } },
    });
    assert.deepEqual(await f.go(), { restarted: [1], failed: [2] });
    assert.match(f.core.failure, /2/);
});

test('a dry run changes nothing', async () => {
    const f = fake([run(1)]);
    assert.deepEqual((await f.go({ dryRun: true })).restarted, [1]);
    assert.deepEqual(f.calls, []);
});
