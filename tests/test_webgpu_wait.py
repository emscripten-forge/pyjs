import asyncio
import sys

import pytest
import pyjs
import pyjs_core


async def test_webgpu_native_compute_readback():
    """What a native WebGPU library (ONNX Runtime, ...) does in one blocking
    call: request adapter and device, run a compute shader, map the result
    buffer and read it, each step a timed `wgpuInstanceWaitAny`. Needs a GPU:
    skips without an adapter, unless the page was opened with
    `require_webgpu` (the CI run with a software GPU)."""
    if "_webgpu_wait" not in sys.builtin_module_names:
        pytest.skip("Runtime built without the WebGPU test fixture")
    if not pyjs.can_run_sync():
        pytest.skip("timed waits need JSPI")
    import _webgpu_wait

    required = pyjs.js.URL.new(pyjs.js.location.href).searchParams.has("require_webgpu")
    if not pyjs.js.Reflect.has(pyjs.js.navigator, "gpu"):
        assert not required, "navigator.gpu is required"
        pytest.skip("navigator.gpu is unavailable")

    values = _webgpu_wait.compute_readback()
    if values is None:
        assert not required, "WebGPU adapter is required"
        pytest.skip("no WebGPU adapter")
    assert values == (7, 10, 13, 16)

    # the same again while another Python task runs during the waits
    ticks = 0

    async def tick():
        nonlocal ticks
        while True:
            ticks += 1
            await asyncio.sleep(0)

    task = asyncio.create_task(tick())
    try:
        assert _webgpu_wait.compute_readback() == (7, 10, 13, 16)
    finally:
        task.cancel()
    assert ticks > 0


async def test_webgpu_timed_wait_reports_a_failed_operation_in_the_callback():
    """A timed wait for an operation that fails: the wait worked (success,
    future completed), the failure is the status the callback gets. The same
    as with a poll (timeout 0), and what a native library checks: a wait
    status "error" means the wait itself broke.

    No GPU needed: the adapter is a fake whose queue rejects
    `onSubmittedWorkDone` (a real browser hardly ever does)."""
    if "_webgpu_wait" not in sys.builtin_module_names:
        pytest.skip("Runtime built without the WebGPU test fixture")
    if not pyjs.can_run_sync():
        pytest.skip("timed waits need JSPI")
    if not pyjs.js.Reflect.has(pyjs.js.navigator, "gpu"):
        pytest.skip("navigator.gpu is unavailable")
    import _webgpu_wait

    restore = pyjs.js.Function("""
        const gpu = navigator.gpu;
        const original = Object.getOwnPropertyDescriptor(gpu, "requestAdapter");
        const device = {
            queue: {onSubmittedWorkDone: () => Promise.reject(new Error("work failed"))},
            lost: new Promise(() => {}),
            destroy() {},
        };
        gpu.requestAdapter = async () => ({requestDevice: async () => device});
        return () => {
            if (original) Object.defineProperty(gpu, "requestAdapter", original);
            else delete gpu.requestAdapter;
        };
    """)()
    try:
        result = _webgpu_wait.wait_for_failed_work()
    finally:
        restore()
    assert result is not None
    wait_succeeded, future_completed, callback_got_error = result
    assert callback_got_error
    assert wait_succeeded
    assert future_completed


async def test_webgpu_wait_preserves_python_tasks():
    if "_webgpu_wait" in sys.builtin_module_names:
        import _webgpu_wait as module

        if not pyjs.jspi_enabled():
            with pytest.raises(RuntimeError, match="instance creation failed"):
                module.wait_for_adapter()
            return

        if not pyjs.js.Reflect.has(pyjs.js.navigator, "gpu"):
            pytest.skip("navigator.gpu is unavailable")

        # Hold the real adapter request until another Python task runs. A
        # headless browser returning null still completes the native future.
        gate = pyjs.js.Function("""
            const gpu = navigator.gpu, request = gpu.requestAdapter;
            const original = Object.getOwnPropertyDescriptor(gpu, "requestAdapter");
            const releases = [];
            gpu.requestAdapter = (...args) => {
                const ready = new Promise(resolve => releases.push(resolve));
                return ready.then(() => request.apply(gpu, args));
            };
            return {oldest() { releases.shift()(); }, newest() { releases.pop()(); }, restore() {
                for (const release of releases) release();
                if (original) Object.defineProperty(gpu, "requestAdapter", original);
                else delete gpu.requestAdapter;
            }};
        """)()

        def sync_wait():
            with pytest.raises(RuntimeError, match="WebGPU wait unavailable"):
                module.wait_for_adapter()

        def check_pending(future_id):
            futures = pyjs_core._module.WebGPU.Internals.futures
            assert pyjs.js.Reflect.get(futures, future_id).size == 0
            gate.oldest()

        async def release_second():
            gate.newest()

        async def request(started):
            started.set()
            module.wait_for_adapter()

        try:
            pyjs.js.Function("f", "f()")(sync_wait)
            gate.oldest()

            # A registration error must resume this stack, not reject JSPI.
            internals = pyjs_core._module.WebGPU.Internals
            futures = internals.futures
            internals.futures = pyjs.js.Function("table", """
                return new Proxy(table, {
                    get(target, key) {
                        if (typeof key === "string" && Number(key) > 0)
                            throw new Error("wait registration failed");
                        return target[key];
                    }
                });
            """)(futures)
            try:
                sync_wait()
            finally:
                internals.futures = futures
                gate.oldest()
            assert pyjs.can_run_sync()

            # Reject the tracked operation before Dawn's native ReadyHook.
            # The real request stays gated until the failed wait has returned.
            insert = internals.futureInsert
            internals.futureInsert = pyjs.js.Function("insert", """
                return id => insert(id, Promise.reject(new Error("GPU operation failed")));
            """)(insert)
            try:
                with pytest.raises(RuntimeError, match="WebGPU request cancelled"):
                    module.wait_for_adapter()
            finally:
                internals.futureInsert = insert
                gate.oldest()
            assert pyjs.can_run_sync()

            task = asyncio.create_task(release_second())
            module.wait_for_adapter(check_pending)
            await task

            # Both stacks are suspended before the later request resumes.
            first_started, second_started = asyncio.Event(), asyncio.Event()
            first = asyncio.create_task(request(first_started))
            await first_started.wait()
            second = asyncio.create_task(request(second_started))
            await second_started.wait()
            gate.newest()
            await second
            assert not first.done()
            gate.oldest()
            await first
        finally:
            gate.restore()
    else:
        pytest.skip("Runtime built without the WebGPU test fixture")
