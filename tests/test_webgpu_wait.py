import asyncio
import importlib.util
import os
import tempfile

import pytest
import pyjs
import pyjs_core


async def test_webgpu_wait_preserves_python_tasks():
    url = pyjs.js.URL.new("/_webgpu_wait.so", pyjs.js.location.href)
    response = await pyjs.js.fetch(url)
    if response.status == 404:
        pytest.skip("Page built without the WebGPU test fixture")
    assert response.ok
    binary = await response.arrayBuffer()
    with tempfile.TemporaryDirectory() as directory:
        path = os.path.join(directory, "_webgpu_wait.so")
        with open(path, "wb") as file:
            file.write(binary.to_py().tobytes())
        spec = importlib.util.spec_from_file_location("_webgpu_wait", path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)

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
