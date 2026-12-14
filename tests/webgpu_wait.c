#include <Python.h>
#include <emscripten.h>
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

static PyMethodDef methods[] = {
    {"wait_for_adapter", wait_for_adapter, METH_VARARGS, "Wait for an adapter with the GIL released."},
    {NULL, NULL, 0, NULL},
};
static struct PyModuleDef module = {PyModuleDef_HEAD_INIT, "_webgpu_wait", NULL, -1, methods};
EMSCRIPTEN_KEEPALIVE PyObject* PyInit__webgpu_wait(void) { return PyModule_Create(&module); }
