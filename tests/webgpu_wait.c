#include <Python.h>
#include <emscripten.h>
#include <stdbool.h>
#include <stdint.h>
#include <webgpu/webgpu.h>

static void adapter_callback(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                             WGPUStringView message, void* userdata1, void* userdata2) {
    (void)message;
    (void)userdata2;
    WGPURequestAdapterStatus* result = userdata1;
    *result = status;
    if (adapter) wgpuAdapterRelease(adapter);
}

static WGPUWaitStatus wait_any(WGPUInstance instance, size_t count,
                               WGPUFutureWaitInfo* waits, uint64_t timeout) {
    WGPUWaitStatus status;
    Py_BEGIN_ALLOW_THREADS
    status = wgpuInstanceWaitAny(instance, count, waits, timeout);
    Py_END_ALLOW_THREADS
    return status;
}

static PyObject* wait_for_adapter(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* check_pending = NULL;
    if (!PyArg_ParseTuple(args, "|O", &check_pending)) return NULL;
    WGPUInstanceFeatureName feature = WGPUInstanceFeatureName_TimedWaitAny;
    WGPUInstanceDescriptor descriptor = WGPU_INSTANCE_DESCRIPTOR_INIT;
    descriptor.requiredFeatureCount = 1;
    descriptor.requiredFeatures = &feature;
    WGPUInstance instance = wgpuCreateInstance(&descriptor);
    if (!instance) return PyErr_Format(PyExc_RuntimeError, "WebGPU instance creation failed");

    WGPURequestAdapterStatus results[2] = {0};
    WGPUFutureWaitInfo waits[2] = {WGPU_FUTURE_WAIT_INFO_INIT, WGPU_FUTURE_WAIT_INFO_INIT};
    WGPURequestAdapterCallbackInfo callback = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    callback.mode = WGPUCallbackMode_WaitAnyOnly;
    callback.callback = adapter_callback;
    int count = check_pending ? 2 : 1;
    for (int i = 0; i < count; ++i) {
        callback.userdata1 = &results[i];
        waits[i].future = wgpuInstanceRequestAdapter(instance, NULL, callback);
    }

    PyObject* result = NULL;
    if (check_pending) {
        // Only the first request is gated. The second is already complete
        // when we wait on the pair, and must win without retaining a waiter.
        if (wait_any(instance, 1, &waits[1], UINT64_MAX) != WGPUWaitStatus_Success ||
            !waits[1].completed) goto failed;
        waits[1].completed = false;
        if (wait_any(instance, 2, waits, UINT64_MAX) != WGPUWaitStatus_Success ||
            !waits[1].completed || waits[0].completed) goto failed;
        for (int i = 0; i < 3; ++i) {
            if (wait_any(instance, 1, waits, 1000000) != WGPUWaitStatus_TimedOut ||
                waits[0].completed || results[0]) goto failed;
        }
        PyObject* checked = PyObject_CallFunction(check_pending, "K",
                                                  (unsigned long long)waits[0].future.id);
        if (!checked) goto cleanup;
        Py_DECREF(checked);
    }
    WGPUWaitStatus status = wait_any(instance, 1, waits, UINT64_MAX);
    if (status == WGPUWaitStatus_Error) {
        if (waits[0].completed) goto failed;
        if (results[0] == WGPURequestAdapterStatus_CallbackCancelled) {
            // Poll before instance teardown: a retired event is already complete.
            if (wait_any(instance, 1, waits, 0) != WGPUWaitStatus_Success ||
                !waits[0].completed) goto failed;
            PyErr_SetString(PyExc_RuntimeError, "WebGPU request cancelled");
            goto cleanup;
        }
        if (results[0]) goto failed;
        PyErr_SetString(PyExc_RuntimeError, "WebGPU wait unavailable");
        goto cleanup;
    }
    if (status != WGPUWaitStatus_Success || !waits[0].completed) goto failed;
    for (int i = 0; i < count; ++i) {
        if (results[i] != WGPURequestAdapterStatus_Success &&
            results[i] != WGPURequestAdapterStatus_Unavailable) goto failed;
    }
    result = Py_NewRef(Py_None);
    goto cleanup;
failed:
    PyErr_SetString(PyExc_RuntimeError, "WebGPU adapter wait failed");
cleanup:
    wgpuInstanceRelease(instance);
    return result;
}

// --- compute_readback: what a native WebGPU library does -------------------
// Everything a library like ONNX Runtime needs a blocking wait for, in one
// call and without returning to Python in between: adapter, device, the GPU
// work being done, mapping the result buffer. Each wait is a timed
// wgpuInstanceWaitAny (the stack is suspended while the browser works).

// what the callbacks hand back (userdata1)
typedef struct {
    int status;          // the callback ran: status + 1 (0: it did not run)
    WGPUAdapter adapter;
    WGPUDevice device;
} Request;

static void adapter_done(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                         WGPUStringView message, void* userdata1, void* userdata2) {
    (void)message;
    (void)userdata2;
    Request* request = userdata1;
    request->status = (int)status + 1;
    request->adapter = adapter;
}

static void device_done(WGPURequestDeviceStatus status, WGPUDevice device,
                        WGPUStringView message, void* userdata1, void* userdata2) {
    (void)message;
    (void)userdata2;
    Request* request = userdata1;
    request->status = (int)status + 1;
    request->device = device;
}

static void work_done(WGPUQueueWorkDoneStatus status, WGPUStringView message,
                      void* userdata1, void* userdata2) {
    (void)message;
    (void)userdata2;
    ((Request*)userdata1)->status = (int)status + 1;
}

static void map_done(WGPUMapAsyncStatus status, WGPUStringView message,
                     void* userdata1, void* userdata2) {
    (void)message;
    (void)userdata2;
    ((Request*)userdata1)->status = (int)status + 1;
}

// Blocks until `future` completed. False: the wait failed or the callback
// did not report `expected`.
static bool wait_for(WGPUInstance instance, WGPUFuture future, Request* request, int expected) {
    WGPUFutureWaitInfo wait = WGPU_FUTURE_WAIT_INFO_INIT;
    wait.future = future;
    return wait_any(instance, 1, &wait, UINT64_MAX) == WGPUWaitStatus_Success &&
           wait.completed && request->status == expected + 1;
}

// Adapter, then device, each with a blocking wait. Returns what failed (NULL:
// nothing); `*device` stays NULL when there is no adapter (no GPU).
static const char* request_device(WGPUInstance instance, WGPUDevice* device) {
    Request request = {0};
    WGPURequestAdapterCallbackInfo adapter_callback_info = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    adapter_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    adapter_callback_info.callback = adapter_done;
    adapter_callback_info.userdata1 = &request;
    WGPUFutureWaitInfo adapter_wait = WGPU_FUTURE_WAIT_INFO_INIT;
    adapter_wait.future = wgpuInstanceRequestAdapter(instance, NULL, adapter_callback_info);
    if (wait_any(instance, 1, &adapter_wait, UINT64_MAX) != WGPUWaitStatus_Success ||
        !adapter_wait.completed) {
        return "waiting for the adapter";
    }
    if (!request.adapter) return NULL;
    WGPUAdapter adapter = request.adapter;

    request = (Request){0};
    WGPURequestDeviceCallbackInfo device_callback_info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    device_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    device_callback_info.callback = device_done;
    device_callback_info.userdata1 = &request;
    WGPUFuture future = wgpuAdapterRequestDevice(adapter, NULL, device_callback_info);
    bool ok = wait_for(instance, future, &request, WGPURequestDeviceStatus_Success);
    wgpuAdapterRelease(adapter);
    if (!ok || !request.device) return "waiting for the device";
    *device = request.device;
    return NULL;
}

// A timed wait for an operation that FAILS (the test makes the queue's
// onSubmittedWorkDone reject). The wait itself worked, so it must report
// success and a completed future, as a poll (timeout 0) does; that the
// operation failed is what the callback's status says.
// Returns (wait succeeded, future completed, callback status is Error),
// None without an adapter.
static PyObject* wait_for_failed_work(PyObject* self, PyObject* args) {
    (void)self;
    (void)args;
    WGPUInstanceFeatureName feature = WGPUInstanceFeatureName_TimedWaitAny;
    WGPUInstanceDescriptor instance_descriptor = WGPU_INSTANCE_DESCRIPTOR_INIT;
    instance_descriptor.requiredFeatureCount = 1;
    instance_descriptor.requiredFeatures = &feature;
    WGPUInstance instance = wgpuCreateInstance(&instance_descriptor);
    if (!instance) return PyErr_Format(PyExc_RuntimeError, "WebGPU instance creation failed");

    PyObject* result = NULL;
    WGPUDevice device = NULL;
    const char* failed = request_device(instance, &device);
    if (failed) {
        PyErr_Format(PyExc_RuntimeError, "WebGPU failed: %s", failed);
    } else if (!device) {
        result = Py_NewRef(Py_None);
    } else {
        Request request = {0};
        WGPUQueueWorkDoneCallbackInfo callback_info = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
        callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
        callback_info.callback = work_done;
        callback_info.userdata1 = &request;
        WGPUQueue queue = wgpuDeviceGetQueue(device);
        WGPUFutureWaitInfo wait = WGPU_FUTURE_WAIT_INFO_INIT;
        wait.future = wgpuQueueOnSubmittedWorkDone(queue, callback_info);
        WGPUWaitStatus status = wait_any(instance, 1, &wait, UINT64_MAX);
        result = Py_BuildValue("(OOO)",
                               status == WGPUWaitStatus_Success ? Py_True : Py_False,
                               wait.completed ? Py_True : Py_False,
                               request.status == WGPUQueueWorkDoneStatus_Error + 1 ? Py_True : Py_False);
        wgpuQueueRelease(queue);
        wgpuDeviceRelease(device);
    }
    wgpuInstanceRelease(instance);
    return result;
}

static const char* SHADER =
    "@group(0) @binding(0) var<storage, read_write> output: array<u32>;\n"
    "@compute @workgroup_size(1)\n"
    "fn main(@builtin(global_invocation_id) id: vec3<u32>) {\n"
    "    output[id.x] = id.x * 3u + 7u;\n"
    "}\n";

// Returns the 4 numbers the compute shader wrote, None without an adapter.
static PyObject* compute_readback(PyObject* self, PyObject* args) {
    (void)self;
    (void)args;
    WGPUInstanceFeatureName feature = WGPUInstanceFeatureName_TimedWaitAny;
    WGPUInstanceDescriptor instance_descriptor = WGPU_INSTANCE_DESCRIPTOR_INIT;
    instance_descriptor.requiredFeatureCount = 1;
    instance_descriptor.requiredFeatures = &feature;
    WGPUInstance instance = wgpuCreateInstance(&instance_descriptor);
    if (!instance) return PyErr_Format(PyExc_RuntimeError, "WebGPU instance creation failed");

    PyObject* result = NULL;
    WGPUDevice device = NULL;
    WGPUBuffer output = NULL, readback = NULL;
    Request request = {0};
    WGPUFuture future;

    const char* failed = request_device(instance, &device);
    if (failed) goto done;
    if (!device) {
        result = Py_NewRef(Py_None);  // no GPU here
        goto done;
    }

    WGPUBufferDescriptor buffer_descriptor = WGPU_BUFFER_DESCRIPTOR_INIT;
    buffer_descriptor.size = 16;
    buffer_descriptor.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    output = wgpuDeviceCreateBuffer(device, &buffer_descriptor);
    buffer_descriptor.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    readback = wgpuDeviceCreateBuffer(device, &buffer_descriptor);

    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code.data = SHADER;
    wgsl.code.length = WGPU_STRLEN;
    WGPUShaderModuleDescriptor module_descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    module_descriptor.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &module_descriptor);

    WGPUComputePipelineDescriptor pipeline_descriptor = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    pipeline_descriptor.compute.module = module;
    pipeline_descriptor.compute.entryPoint.data = "main";
    pipeline_descriptor.compute.entryPoint.length = WGPU_STRLEN;
    WGPUComputePipeline pipeline = wgpuDeviceCreateComputePipeline(device, &pipeline_descriptor);

    WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
    entry.binding = 0;
    entry.buffer = output;
    entry.size = 16;
    WGPUBindGroupLayout layout = wgpuComputePipelineGetBindGroupLayout(pipeline, 0);
    WGPUBindGroupDescriptor bind_descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bind_descriptor.layout = layout;
    bind_descriptor.entryCount = 1;
    bind_descriptor.entries = &entry;
    WGPUBindGroup bind_group = wgpuDeviceCreateBindGroup(device, &bind_descriptor);

    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, NULL);
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(encoder, NULL);
    wgpuComputePassEncoderSetPipeline(pass, pipeline);
    wgpuComputePassEncoderSetBindGroup(pass, 0, bind_group, 0, NULL);
    wgpuComputePassEncoderDispatchWorkgroups(pass, 4, 1, 1);
    wgpuComputePassEncoderEnd(pass);
    wgpuCommandEncoderCopyBufferToBuffer(encoder, output, 0, readback, 0, 16);
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, NULL);
    WGPUQueue queue = wgpuDeviceGetQueue(device);
    wgpuQueueSubmit(queue, 1, &commands);

    // the GPU finished the submitted work
    request = (Request){0};
    WGPUQueueWorkDoneCallbackInfo work_callback_info = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    work_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    work_callback_info.callback = work_done;
    work_callback_info.userdata1 = &request;
    future = wgpuQueueOnSubmittedWorkDone(queue, work_callback_info);
    if (!wait_for(instance, future, &request, WGPUQueueWorkDoneStatus_Success)) {
        failed = "waiting for the submitted work";
    }

    wgpuQueueRelease(queue);
    wgpuCommandBufferRelease(commands);
    wgpuComputePassEncoderRelease(pass);
    wgpuCommandEncoderRelease(encoder);
    wgpuBindGroupRelease(bind_group);
    wgpuBindGroupLayoutRelease(layout);
    wgpuComputePipelineRelease(pipeline);
    wgpuShaderModuleRelease(module);
    if (failed) goto done;

    // the result on the CPU
    request = (Request){0};
    WGPUBufferMapCallbackInfo map_callback_info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    map_callback_info.mode = WGPUCallbackMode_WaitAnyOnly;
    map_callback_info.callback = map_done;
    map_callback_info.userdata1 = &request;
    future = wgpuBufferMapAsync(readback, WGPUMapMode_Read, 0, 16, map_callback_info);
    if (!wait_for(instance, future, &request, WGPUMapAsyncStatus_Success)) {
        failed = "waiting for the mapped buffer";
        goto done;
    }
    const uint32_t* values = wgpuBufferGetConstMappedRange(readback, 0, 16);
    if (!values) {
        failed = "reading the mapped buffer";
        goto done;
    }
    result = Py_BuildValue("(IIII)", values[0], values[1], values[2], values[3]);
    wgpuBufferUnmap(readback);

done:
    if (failed) PyErr_Format(PyExc_RuntimeError, "WebGPU compute failed: %s", failed);
    if (readback) wgpuBufferRelease(readback);
    if (output) wgpuBufferRelease(output);
    if (device) {
        wgpuDeviceDestroy(device);
        wgpuDeviceRelease(device);
    }
    wgpuInstanceRelease(instance);
    return result;
}

static PyMethodDef methods[] = {
    {"wait_for_adapter", wait_for_adapter, METH_VARARGS, "Wait for an adapter with the GIL released."},
    {"wait_for_failed_work", wait_for_failed_work, METH_NOARGS,
     "Timed wait for a queue.onSubmittedWorkDone that fails."},
    {"compute_readback", compute_readback, METH_NOARGS,
     "Run a compute shader natively and read the result back, blocking on timed waits."},
    {NULL, NULL, 0, NULL},
};
static struct PyModuleDef module = {PyModuleDef_HEAD_INIT, "_webgpu_wait", NULL, -1, methods};
EMSCRIPTEN_KEEPALIVE PyObject* PyInit__webgpu_wait(void) { return PyModule_Create(&module); }
