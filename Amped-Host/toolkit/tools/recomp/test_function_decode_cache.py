"""A reused decode must retain control flow and avoid another Capstone pass."""
from dataclasses import asdict
from .disasm import Disassembler


def instrument(disasm):
    original = disasm._disassemble_function
    calls = []
    def counted(*args):
        calls.append(args)
        return original(*args)
    disasm._disassemble_function = counted
    return calls


def test_cache_keeps_output_and_separate_lists():
    d = Disassembler()
    calls = instrument(d)
    code = bytes.fromhex('31c0c3')
    a = d.disassemble_function(code, 0x1000, 0x1003, cache=True)
    b = d.disassemble_function(code, 0x1000, 0x1003, cache=True)
    assert len(calls) == 1
    assert a is not b
    assert [asdict(i) for i in a] == [asdict(i) for i in b]
    a.clear()
    assert len(d.disassemble_function(code, 0x1000, 0x1003, cache=True)) == 2
    assert len(calls) == 1


def test_cache_identity_includes_bytes_bounds_start_and_resync():
    d = Disassembler()
    calls = instrument(d)
    code = bytes.fromhex('9090c3')
    for data, start, end, resync in [
        (code, 0x1000, 0x1003, ()),
        (b'\x90\xc3\xc3', 0x1000, 0x1003, ()),
        (code, 0x1000, 0x1002, ()),
        (code, 0x2000, 0x2003, ()),
        (code, 0x1000, 0x1003, (0x1001, 0x1002)),
        (code, 0x1000, 0x1003, (0x1002, 0x1001)),
    ]:
        cached = d.disassemble_function(data, start, end, resync=resync, cache=True)
        plain = Disassembler().disassemble_function(data, start, end, resync=resync)
        assert [asdict(i) for i in cached] == [asdict(i) for i in plain]
    assert len(calls) == 5


def test_uncached_probes_do_not_accumulate_and_empty_is_cached():
    d = Disassembler()
    calls = instrument(d)
    for _ in range(2):
        assert d.disassemble_function(b'\xc3', 0x1000, 0x1001)
    assert len(calls) == 2 and not d._functions
    for _ in range(2):
        assert d.disassemble_function(b'\x0f', 0x1000, 0x1001, cache=True) == []
    assert len(calls) == 3
    assert d.disassemble_function(b'', 0x1000, 0x1000, cache=True) == []


def test_resync_iterator_is_not_consumed_by_the_cache_key():
    code = bytes.fromhex('b890909090c3')
    cached = Disassembler().disassemble_function(
        code, 0x1000, 0x1006, resync=iter([0x1001]), cache=True)
    plain = Disassembler().disassemble_function(
        code, 0x1000, 0x1006, resync=[0x1001])
    assert [asdict(i) for i in cached] == [asdict(i) for i in plain]
