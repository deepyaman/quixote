import pyarrow as pa
import pytest
import quixote as qe
from runtime_factory import make_runtime


def test_budget_failure_and_retry():
    with make_runtime(memory_limit="64 KiB") as runtime, qe.Session(runtime, query_memory_limit="32 KiB") as session:
        q = session.from_arrow(pa.record_batch({"x": list(range(8192))})).select(qe.col("x") + 1)
        with pytest.raises(qe.ResourceLimitError) as failure:
            q.collect()
        assert isinstance(failure.value, MemoryError)
        assert runtime.stats()["working_live_bytes"] == 0
        assert runtime.stats()["active_reserved_bytes"] == 0
        small = session.from_arrow(pa.record_batch({"x": [2]}))
        assert pa.table(small.collect()).to_pydict() == {"x": [2]}


def test_binding_errors():
    with make_runtime() as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.record_batch({"x": [1], "b": [True]}))
        with pytest.raises(ValueError):
            q.select(qe.col("missing"))
        with pytest.raises(TypeError):
            q.select(qe.col("x") + qe.col("b"))
        with pytest.raises(NotImplementedError):
            session.from_arrow(pa.array([1], type=pa.duration("ms")))


def test_real_pmr_upstream_failure():
    import _quixote_test as support

    with pytest.raises(qe.ResourceLimitError):
        support.allocate(False)
    with pytest.raises(MemoryError) as failure:
        support.allocate(True)
    assert type(failure.value) is MemoryError


def test_python_producer_exception_survives_worker():
    import _quixote_test as support

    class ProducerFailure(Exception):
        pass

    error = ProducerFailure("producer marker")
    released = []

    def pull():
        raise error

    class Producer:
        def __arrow_c_stream__(self, requested_schema=None):
            return support.stream(pa.schema([("x", pa.int64())]), pull, lambda: released.append(True))

    with make_runtime() as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(Producer())
        with pytest.raises(ProducerFailure) as failure:
            q.collect()
        assert failure.value is error
        assert released == [True]
        assert runtime.stats()["active_reserved_bytes"] == 0


def test_failed_producer_does_not_retain_its_traceback():
    import gc
    import weakref
    import _quixote_test as support

    def run():
        error = RuntimeError("original producer failure")

        def pull():
            raise error

        class Producer:
            def __arrow_c_stream__(self, requested_schema=None):
                return support.stream(pa.schema([("x", pa.int64())]), pull, lambda: None)

        producer = Producer()
        owner = weakref.ref(producer)
        with make_runtime() as runtime, qe.Session(runtime) as session:
            query = session.from_arrow(producer)
            with pytest.raises(RuntimeError, match="original producer failure"):
                query.collect()
        return owner

    owner = run()
    gc.collect()
    assert owner() is None


def test_failed_stream_releases_python_traceback():
    import gc
    import weakref
    import _quixote_test as support

    def run():
        error = RuntimeError("stream producer failure")

        def pull():
            raise error

        class Producer:
            def __arrow_c_stream__(self, requested_schema=None):
                return support.stream(pa.schema([("x", pa.int64())]), pull, lambda: None)

        producer = Producer()
        owner = weakref.ref(producer)
        with make_runtime() as runtime, qe.Session(runtime) as session:
            stream = session.from_arrow(producer).stream()
            with pytest.raises(RuntimeError, match="stream producer failure"):
                next(stream)
        return owner

    owner = run()
    gc.collect()
    assert owner() is None
