(function () {
    // Capture built-ins before user code can replace them.
    const create = Object.create;
    const describe = Object.getOwnPropertyDescriptor;
    const defineProperty = Object.defineProperty;
    const ownNames = Object.getOwnPropertyNames;
    const hasOwn = Function.prototype.call.bind(Object.prototype.hasOwnProperty);
    const asString = String;
    const TypeException = TypeError;
    const RangeException = RangeError;
    const isFiniteNumber = Number.isFinite;

    const ProxyConstructor = typeof Proxy === 'function' ? Proxy : undefined;
    const get = Reflect.get;
    const set = Reflect.set;
    const define = Reflect.defineProperty;
    const remove = Reflect.deleteProperty;
    const apply = Reflect.apply;
    const byteLength = Function.prototype.call.bind(describe(ArrayBuffer.prototype, 'byteLength').get);
    const Float64 = Float64Array;
    const typedArrayPrototype = Object.getPrototypeOf(Float64.prototype);
    const typedArrayTag = describe(typedArrayPrototype, Symbol.toStringTag).get;
    const typedArrayLength = describe(typedArrayPrototype, 'length').get;
    const typedArrayBuffer = describe(typedArrayPrototype, 'buffer').get;
    const typedArraySet = typedArrayPrototype.set;

    function createNumericInputFactory(bridge) {
        return function (channel, snapshot, name) {
            // Intercept value and descriptor reads so the placeholder never escapes.
            function materialize(key) {
                if (key !== 'value' || snapshot === undefined) return;
                const descriptor = create(null);
                descriptor.value = bridge.materialize(snapshot, name);
                define(channel, key, descriptor);
                snapshot = undefined;
            }

            const handler = create(null);
            handler.get = function (target, key, receiver) {
                materialize(key);
                return get(target, key, receiver);
            };
            handler.getOwnPropertyDescriptor = function (target, key) {
                materialize(key);
                return describe(target, key);
            };
            handler.defineProperty = function (target, key, descriptor) {
                materialize(key);
                return define(target, key, descriptor);
            };
            handler.deleteProperty = function (target, key) {
                const deleted = remove(target, key);
                if (deleted && key === 'value') snapshot = undefined;
                return deleted;
            };
            handler.set = function (target, key, value, receiver) {
                if (key !== 'value' || snapshot === undefined || receiver !== proxy)
                    return set(target, key, value, receiver);

                const written = set(target, key, value, target);
                if (written) snapshot = undefined;
                return written;
            };

            const proxy = new ProxyConstructor(channel, handler);
            return proxy;
        };
    }

    function consoleFactory(sink) {
        function text(args) {
            let result = '';
            for (let i = 0; i < args.length; ++i) {
                if (i) result += ' ';
                result += asString(args[i]);
            }
            return result;
        }

        return {
            log: function () { sink.log(text(arguments)); },
            warn: function () { sink.warn(text(arguments)); },
            error: function () { sink.error(text(arguments)); }
        };
    }

    function decodedTextFunction(text) {
        return function () { return text; };
    }

    function conversionFunction(results) {
        return function (type) {
            if (typeof type !== 'number' || !hasOwn(results, type))
                throw new TypeException('Unknown EPICS conversion type');
            const result = results[type];
            if (hasOwn(result, 'error')) throw new RangeException(result.error);
            return result.value;
        };
    }

    function bufferSize(buffer) {
        try {
            return byteLength(buffer);
        } catch (ignored) {
            return undefined;
        }
    }

    function float64Snapshot(view, maximum, errors) {
        if (apply(typedArrayTag, view, []) !== 'Float64Array') return null;
        const size = apply(typedArrayLength, view, []);
        if (size === 0) return errors.Empty;
        if (size > maximum) return errors.TooLong;
        const snapshot = new Float64(size);
        apply(typedArraySet, snapshot, [view]);
        return apply(typedArrayBuffer, snapshot, []);
    }

    function waveformSnapshot(array, maximum, errors) {
        function failure(error, index) {
            const result = create(null);
            result.error = error;
            result.index = index;
            return result;
        }

        try {
            const length = array.length;
            if (typeof length !== 'number' || length < 0 || length % 1 !== 0) return;
            if (length === 0) return failure(errors.Empty);
            if (length > maximum) return failure(errors.TooLong);

            const snapshot = create(null);
            snapshot.length = length;
            for (let i = 0; i < length; ++i) {
                const element = describe(array, i);
                if (!element) return failure(errors.MissingSample, i);
                if (!hasOwn(element, 'value')) return failure(errors.AccessorSample, i);
                if (!isFiniteNumber(element.value))
                    return failure(typeof element.value === 'number' ? errors.NonFiniteSample : errors.NonNumericSample, i);
                snapshot[i] = element.value;
            }
            return snapshot;
        } catch (ignored) {}
    }

    function runScript(script, inputs, outputs, console, types, keys, configuredKeys) {
        try {
            const known = create(null);
            const original = create(null);
            for (let i = 0; i < keys.length; ++i) {
                const key = keys[i];
                const configured = configuredKeys[i];
                known[key] = true;
                original[key] = outputs[key];
                if (!configured) continue;

                known[configured] = true;
                const descriptor = create(null);
                descriptor.get = function () { return outputs[key]; };
                descriptor.set = function (value) { outputs[key] = value; };
                defineProperty(outputs, configured, descriptor);
            }

            script(inputs, outputs, console, types);

            const names = ownNames(outputs);
            const unknown = create(null);
            unknown.length = 0;
            for (let i = 0; i < names.length; ++i) {
                if (!hasOwn(known, names[i])) unknown[unknown.length++] = names[i];
            }

            const values = create(null);
            const malformed = create(null);
            for (let i = 0; i < keys.length; ++i) {
                const key = keys[i];
                const channel = outputs[key];
                if (channel && hasOwn(channel, 'value')) values[key] = channel.value;
                else if (channel !== original[key] && hasOwn(outputs, key)) malformed[key] = true;
            }
            return {success: true, values: values, unknown: unknown, malformed: malformed};
        } catch (error) {
            let message = 'JavaScript exception';
            let line = 0;
            try {
                message = asString(error);
                if (error != null && typeof error.lineNumber === 'number') line = error.lineNumber;
            } catch (ignored) {}
            return {success: false, message: message, lineNumber: line};
        }
    }

    return {
        addTimestampLookup: function (channel, worker, input, run) {
            const descriptor = create(null);
            descriptor.value = function () { return worker.lookupTimestamp(input, run); };
            defineProperty(channel, "getTimestamp", descriptor);
        },
        createNumericInputFactory: ProxyConstructor ? createNumericInputFactory : undefined,
        consoleFactory: consoleFactory,
        decodedTextFunction: decodedTextFunction,
        conversionFunction: conversionFunction,
        bufferSize: bufferSize,
        float64Snapshot: float64Snapshot,
        waveformSnapshot: waveformSnapshot,
        runScript: runScript
    };
})()
