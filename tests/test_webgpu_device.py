import pyjs


async def test_webgpu_device():
    """Request a WebGPU adapter + device from Python (awaiting the JS
    promises). Headless browsers / CI runners often have no WebGPU or no
    adapter: then there is nothing to test."""
    required = pyjs.js.URL.new(pyjs.js.location.href).searchParams.has("require_webgpu")
    if not pyjs.js.Reflect.has(pyjs.js.navigator, "gpu"):
        assert not required, "navigator.gpu is required"
        print("skip test_webgpu_device: navigator.gpu is not available")
        return
    gpu = pyjs.js.navigator.gpu

    # needs no adapter
    assert gpu.getPreferredCanvasFormat() in ("bgra8unorm", "rgba8unorm")

    # (resolves with null without an adapter: jsnull, which is falsy)
    adapter = await gpu.requestAdapter()
    if not adapter:
        assert not required, "WebGPU adapter is required"
        print("skip adapter/device part of test_webgpu_device: no adapter")
        return

    device = await adapter.requestDevice()
    try:
        assert device is not None
        assert device.limits.maxComputeWorkgroupSizeX >= 1
        compute = pyjs.js.Function("device", """
            return (async () => {
                const output = device.createBuffer({
                    size: 16, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC
                });
                const readback = device.createBuffer({
                    size: 16, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ
                });
                try {
                    const module = device.createShaderModule({code: `
                        @group(0) @binding(0) var<storage, read_write> output: array<u32>;
                        @compute @workgroup_size(1)
                        fn main(@builtin(global_invocation_id) id: vec3<u32>) {
                            output[id.x] = id.x * 3u + 7u;
                        }
                    `});
                    const pipeline = device.createComputePipeline({
                        layout: "auto", compute: {module, entryPoint: "main"}
                    });
                    const bindings = device.createBindGroup({
                        layout: pipeline.getBindGroupLayout(0),
                        entries: [{binding: 0, resource: {buffer: output}}]
                    });
                    const commands = device.createCommandEncoder();
                    const pass = commands.beginComputePass();
                    pass.setPipeline(pipeline);
                    pass.setBindGroup(0, bindings);
                    pass.dispatchWorkgroups(4);
                    pass.end();
                    commands.copyBufferToBuffer(output, 0, readback, 0, 16);
                    device.queue.submit([commands.finish()]);
                    await readback.mapAsync(GPUMapMode.READ);
                    return Array.from(new Uint32Array(readback.getMappedRange())).join(",");
                } finally {
                    readback.destroy();
                    output.destroy();
                }
            })();
        """)
        assert await compute(device) == "7,10,13,16"
    finally:
        device.destroy()
