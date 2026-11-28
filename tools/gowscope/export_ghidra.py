"""Recover layouts and export decompiled C from an analyzed GOW3 program or PRX."""

import argparse
import os
import re
import struct
import sys
import tempfile
import threading
import time
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
from itertools import chain
from pathlib import Path

import pyghidra


def progress(message):
    print(message, file=sys.stderr, flush=True)


def decompile(decompiler, function, monitor):
    result = decompiler.decompileFunction(function, 30, monitor)
    if not result.decompileCompleted() or result.getDecompiledFunction() is None:
        raise RuntimeError(f"{function.getEntryPoint()}: {result.getErrorMessage()}")
    return result


def literal(node):
    from ghidra.program.model.pcode import PcodeOp

    while not node.isConstant():
        definition = node.getDef()
        if definition is None:
            return None
        opcode = definition.getOpcode()
        if opcode in (PcodeOp.COPY, PcodeOp.CAST):
            node = definition.getInput(0)
        elif opcode == PcodeOp.PTRSUB and definition.getInput(0).isConstant() and (
            definition.getInput(0).getOffset() == 0
        ):
            node = definition.getInput(1)
        else:
            return None
    return node.getOffset()


def registrations(program, high_function, registrar, address):
    from ghidra.program.model.data import StringDataInstance
    from ghidra.program.model.pcode import PcodeOp

    handlers = {}
    for call in high_function.getPcodeOps():
        if call.getOpcode() != PcodeOp.CALL or call.getNumInputs() < 3:
            continue
        if call.getInput(0).getAddress() != registrar:
            continue
        string_va, handler_va = (literal(call.getInput(i)) for i in (1, 2))
        if string_va is None or handler_va is None:
            continue
        data = program.getListing().getDefinedDataAt(address(string_va))
        if data is None or not data.hasStringValue():
            continue
        name = str(StringDataInstance.getStringDataInstance(data).getStringValue())
        handler = program.getFunctionManager().getFunctionAt(address(handler_va))
        if re.fullmatch(r"SCR_[A-Za-z0-9_]+", name) and handler is not None:
            handlers.setdefault(handler_va, set()).add(name)
    return handlers


def recover_layout(program, constructor, high_function, tables, monitor):
    from ghidra.app.decompiler.util import FillOutStructureHelper
    from ghidra.program.model.data import CategoryPath, PointerDataType, VoidDataType

    symbols = high_function.getLocalSymbolMap()
    pointer_size = program.getDefaultPointerSize()
    if not symbols.getNumParams():
        return None
    first = symbols.getParamSymbol(0)
    if first.getSize() != pointer_size:
        return None

    helper = FillOutStructureHelper(program, monitor)
    layout = helper.processStructure(first.getHighVariable(), constructor, True, False, None)
    if layout is None:
        return None

    matches = set()
    stores = helper.getStorePcodeOps()
    for access in stores:
        value = access.getPcodeOp().getInput(2)
        if access.getOffset() != 0 or value.getSize() != pointer_size:
            continue
        target = literal(value)
        if target in tables:
            matches.add(target)
    if len(matches) != 1:
        return None

    table = next(iter(matches))
    slots = tables[table]
    layout.setCategoryPath(CategoryPath("/GOW3/Recovered"))
    layout.setName(f"Class_{table:08x}")
    layout.setDescription(
        f"Partial layout from {constructor.getEntryPoint()}; "
        f"minimum observed extent 0x{layout.getLength():x}, allocation size unknown."
    )
    vptr = PointerDataType(PointerDataType(VoidDataType.dataType))
    layout.replaceAtOffset(
        0, vptr, pointer_size, "vptr",
        f"Table {table:08x}; verified function slots {', '.join(map(str, slots))}.",
    )
    sites = defaultdict(set)
    for accesses in (stores, helper.getLoadPcodeOps()):
        for access in accesses:
            sites[int(access.getOffset())].add(str(access.getPcodeOp().getSeqnum().getTarget()))
    for component in layout.getDefinedComponents():
        offset = component.getOffset()
        if offset:
            component.setFieldName(f"field_{offset:x}")
            evidence = ", ".join(sorted(sites[offset])[:3])
            component.setComment(f"+0x{offset:x}; observed at {evidence}")
    return table, layout, first


def render_layout(layout):
    from ghidra.program.model.data import AbstractFloatDataType

    name = layout.getName()
    lines = [
        f"/* {layout.getDescription()} */",
        f"typedef struct {name} {{",
    ]
    cursor = 0
    for component in layout.getDefinedComponents():
        offset, length = component.getOffset(), component.getLength()
        if offset > cursor:
            lines.append(f"    uint8_t _unknown_{cursor:x}[0x{offset - cursor:x}];")
        field = component.getFieldName()
        if field == "vptr":
            declaration = "void **vptr"
        elif isinstance(component.getDataType(), AbstractFloatDataType) and length in (4, 8):
            float_type = {4: "float", 8: "double"}[length]
            declaration = f"{float_type} {field}"
        elif length in (1, 2, 4, 8):
            declaration = f"uint{length * 8}_t {field}"
        else:
            declaration = f"uint8_t {field}[0x{length:x}]"
        lines.append(f"    {declaration}; /* {component.getComment()} */")
        cursor = offset + length
    if cursor < layout.getLength():
        lines.append(f"    uint8_t _unknown_{cursor:x}[0x{layout.getLength() - cursor:x}];")
    lines.extend([f"}} {name};", ""])
    return "\n".join(lines)


def referencing_functions(program, target, is_candidate):
    references = program.getReferenceManager().getReferencesTo(target)
    functions = program.getFunctionManager()
    for reference in references:
        if is_candidate(reference.getReferenceType()):
            function = functions.getFunctionContaining(reference.getFromAddress())
            if function is not None:
                yield function.getEntryPoint().getOffset()


def scan_vtables(program, space, function_entries):
    from jpype import JArray, JByte

    memory = program.getMemory()
    constructors = defaultdict(dict)
    for block in memory.getBlocks():
        start = block.getStart()
        if start.getAddressSpace() != space or block.isExecute() or not block.isInitialized():
            continue
        base, size = start.getOffset(), block.getSize()
        alignment = (-base) % 8
        count = (size - alignment) // 8
        if count < 4:
            continue
        raw = JArray(JByte)(count * 8)
        if memory.getBytes(start.add(alignment), raw) != count * 8:
            raise OSError(f"{block.getName()}: incomplete read while scanning vtables")
        words = struct.unpack(f"<{count}Q", bytes(raw))
        for index in range(count - 3):
            if words[index] not in function_entries:
                continue
            slots = tuple(slot for slot in range(4) if words[index + slot] in function_entries)
            if len(slots) < 3:
                continue
            table = base + alignment + index * 8
            for entry in referencing_functions(program, space.getAddress(table), lambda ref: ref.isData()):
                constructors[entry][table] = slots
    return constructors


def apply_recovery(program, recovered, handlers):
    from ghidra.program.model.data import DataTypeConflictHandler, PointerDataType
    from ghidra.program.model.symbol import SourceType

    manager = program.getDataTypeManager()
    layouts = {}
    for table, layout, _ in recovered:
        if table not in layouts or layouts[table].getLength() < layout.getLength():
            layouts[table] = layout
    layouts = {
        table: manager.resolve(layout, DataTypeConflictHandler.KEEP_HANDLER)
        for table, layout in sorted(layouts.items())
    }
    for table, _, parameter in recovered:
        function = parameter.getHighFunction().getFunction()
        saved = function.getParameters()
        if (function.getSignatureSource() != SourceType.DEFAULT and len(saved)
                and not saved[0].isAutoParameter()
                and saved[0].getSource().isLowerOrEqualPriorityThan(SourceType.ANALYSIS)
                and saved[0].getVariableStorage() == parameter.getStorage()):
            saved[0].setDataType(PointerDataType(layouts[table]), SourceType.ANALYSIS)

    functions = program.getFunctionManager()
    address = program.getAddressFactory().getDefaultAddressSpace().getAddress
    used_names = defaultdict(set)
    for va, names in handlers.items():
        for name in names:
            used_names[name].add(va)
    for va, names in sorted(handlers.items()):
        handler = functions.getFunctionAt(address(va))
        if len(names) == 1 and handler.getSymbol().getSource() == SourceType.DEFAULT:
            name = next(iter(names))
            if len(used_names[name]) == 1:
                handler.setName(name, SourceType.ANALYSIS)
    return layouts


def resolve_imports(program, monitor):
    from ghidra.app.util.importer import MessageLog
    from jpype import JClass

    analyzer = JClass("orbis.analysis.NIDAnalyzer")()
    log = MessageLog()
    if not analyzer.canAnalyze(program) or not analyzer.added(program, program.getMemory(), monitor, log):
        raise RuntimeError(f"GhidraOrbis could not resolve imports: {log}")


def apply_libc_signatures(program, functions, ghidra, monitor):
    from ghidra.app.cmd.function import ApplyFunctionSignatureCmd
    from ghidra.program.model.data import FileDataTypeManager, FunctionDefinition
    from ghidra.program.model.symbol import SourceType
    from java.io import File

    functions_by_name = defaultdict(list)
    seen = set()
    for function in functions:
        target = function.getThunkedFunction(True) if function.isThunk() else function
        library = str(target.getParentNamespace().getName(True))
        name = str(target.getName())
        if (target.isExternal()
                and (library == "libc.prx" or (library, name) == ("libScePosix.prx", "munmap"))
                and target.getSignatureSource() == SourceType.DEFAULT and target.getEntryPoint() not in seen):
            seen.add(target.getEntryPoint())
            functions_by_name[name].append(target)
    path = ghidra / "Ghidra/Features/Base/data/typeinfo/generic/generic_clib_64.gdt"
    archive = FileDataTypeManager.openFileArchive(File(str(path)), False)
    count = 0
    try:
        definitions = defaultdict(list)
        for data_type in archive.getAllDataTypes():
            if isinstance(data_type, FunctionDefinition) and str(data_type.getName()) in functions_by_name:
                definitions[str(data_type.getName())].append(data_type)
        for name, matches in definitions.items():
            if len(matches) != 1:
                continue
            for function in functions_by_name[name]:
                command = ApplyFunctionSignatureCmd(function.getEntryPoint(), matches[0], SourceType.IMPORTED)
                if not command.applyTo(program, monitor):
                    raise RuntimeError(f"{name}: {command.getStatusMsg()}")
                count += 1
    finally:
        archive.close()
    return count


def recover_signatures(program, functions, monitor):
    from ghidra.app.cmd.function import DecompilerParameterIdCmd
    from ghidra.app.plugin.core.analysis import AutoAnalysisManager
    from ghidra.program.model.address import AddressSet
    from ghidra.program.model.symbol import SourceType

    entries = AddressSet()
    for function in functions:
        entry = function.getEntryPoint()
        entries.add(entry, entry)
    pool = AutoAnalysisManager.getSharedAnalsysThreadPool()
    progress(f"Recovering signatures in call order with {pool.getMaxThreadCount()} JVM workers")
    command = DecompilerParameterIdCmd("Recover signatures", entries, SourceType.DEFAULT, True, False, 30)
    if not command.applyTo(program, monitor):
        raise RuntimeError(command.getStatusMsg())
    monitor.checkCancelled()


def apply_fios_signatures(program, functions, is_library, monitor):
    from ghidra.app.cmd.function import ApplyFunctionSignatureCmd
    from ghidra.program.model.data import (
        CharDataType, FunctionDefinitionDataType, IntegerDataType, LongDataType,
        ParameterDefinitionImpl, PointerDataType, UnsignedIntegerDataType, VoidDataType,
    )
    from ghidra.program.model.symbol import SourceType

    library = "libSceFios2.prx"
    if is_library and str(program.getName()).lower() != library.lower():
        return 0
    integer = IntegerDataType.dataType
    word = LongDataType.dataType
    handle = UnsignedIntegerDataType.dataType
    attributes = ("attributes", PointerDataType())
    handle_out = ("handle", PointerDataType(handle))
    path = ("path", PointerDataType(CharDataType.dataType))
    options = ("options", PointerDataType())
    # Verify against the PRX bodies. OpenSync forwards OpenWithModeSync's EAX result.
    definitions = {
        "sceFiosInitialize": (0x01001090, integer, (("parameters", PointerDataType()),)),
        "sceFiosFHOpenWithModeSync": (0x0100AAC0, integer, (attributes, handle_out, path, options, ("mode", handle))),
        "sceFiosFHOpenSync": (0x0100AC90, integer, (attributes, handle_out, path, options)),
        "sceFiosFHReadSync": (0x0100B150, word, (
            attributes, ("handle", handle), ("buffer", PointerDataType(VoidDataType.dataType)), ("length", word),
        )),
        "sceFiosFHCloseSync": (0x0100BF40, integer, (attributes, ("handle", handle))),
    }
    count = 0
    for function in functions:
        target = function.getThunkedFunction(True) if function.isThunk() else function
        name = str(target.getName())
        if name not in definitions or target.getSignatureSource() != SourceType.DEFAULT:
            continue
        entry, return_type, params = definitions[name]
        if is_library:
            if target.isExternal() or target.getEntryPoint().getOffset() != entry:
                continue
        elif not target.isExternal() or str(target.getParentNamespace().getName(True)) != library:
            continue
        signature = FunctionDefinitionDataType(name)
        signature.setReturnType(return_type)
        signature.setArguments([ParameterDefinitionImpl(param, data_type, None) for param, data_type in params])
        command = ApplyFunctionSignatureCmd(target.getEntryPoint(), signature, SourceType.IMPORTED)
        if not command.applyTo(program, monitor):
            raise RuntimeError(f"{name}: {command.getStatusMsg()}")
        count += 1
    return count


def apply_verified_abi(program, is_library):
    from ghidra.program.model.data import (
        CharDataType, IntegerDataType, PointerDataType, Undefined, UnsignedIntegerDataType,
        UnsignedLongDataType, VoidDataType,
    )
    from ghidra.program.model.listing import Function, ParameterImpl
    from ghidra.program.model.symbol import SourceType
    from java.util import ArrayList

    address = program.getAddressFactory().getDefaultAddressSpace().getAddress
    functions = program.getFunctionManager()
    char_ptr = PointerDataType(CharDataType.dataType)
    uint = UnsignedIntegerDataType.dataType
    byte = Undefined.getUndefinedDataType(1)
    void = VoidDataType.dataType
    name = str(program.getName()).lower()
    if is_library and name == "libc.prx":
        integer = IntegerDataType.dataType
        size = UnsignedLongDataType.dataType
        stream = functions.getFunctionAt(address(0x01007E10)).getParameter(0).getDataType()  # fprintf
        wide_ptr = functions.getFunctionAt(address(0x01008860)).getParameter(1).getDataType()  # fwprintf
        fmt = (("format", char_ptr, None),)
        wide_fmt = (("format", wide_ptr, None),)
        # The _s stdio variants initialize gp_offset to 8, 16 or 24 for one, two or three fixed arguments.
        signatures = tuple(
            (entry, integer, True, params)
            for entries, params in (
                ((0x01001FA0, 0x01002FB0), fmt),  # printf_s, scanf_s
                ((0x01005B50, 0x01005CB0), wide_fmt),  # wprintf_s, wscanf_s
                ((0x01001180, 0x010013F0), (("stream", stream, None), *fmt)),  # fprintf_s, fscanf_s
                ((0x01001520, 0x01001680), (("stream", stream, None), *wide_fmt)),  # fwprintf_s, fwscanf_s
                ((0x010034F0,), (("input", char_ptr, None), *fmt)),  # sscanf_s
                ((0x01003EF0,), (("input", wide_ptr, None), *wide_fmt)),  # swscanf_s
                ((0x010030E0, 0x01003360), (("buffer", char_ptr, None), ("size", size, None), *fmt)),
                ((0x01003220, 0x01003D50), (("buffer", wide_ptr, None), ("size", size, None), *wide_fmt)),
                # The Fios open wrapper uses gp_offset 16 at 0102750d, then reads the optional mode.
                ((0x01027470,), (("path", char_ptr, None), ("flags", integer, None))),
            )
            for entry in entries
        )
        open_args = (("out_stream", PointerDataType(stream), None),
                     ("path", char_ptr, None), ("mode", char_ptr, None))
        word_ptr = PointerDataType(size)
        # These callers use signed EAX results. The adapter at 01017f1d tail-jumps to the variadic open.
        signatures += (
            (0x010010A0, integer, False, open_args),
            (0x010012D0, integer, False, (*open_args, ("stream", stream, None))),
            (0x01005E60, integer, False, (("message", char_ptr, None), ("length", size, None))),
            (0x01017ED0, integer, False, (
                ("path", char_ptr, None), ("flags", uint, None), ("restrict_mode", integer, None),
            )),
            (0x01052EE0, integer, False, (
                ("image", PointerDataType(), None), ("pid", integer, None), ("ip", size, None),
                ("segment_base", word_ptr, None), ("map_offset", word_ptr, None),
                ("path", char_ptr, None), ("path_size", size, None),
            )),
            (0x01057340, integer, False, (
                ("address_space", Undefined.getUndefinedDataType(8), None), ("pid", integer, None),
                ("ip", size, None), ("name", char_ptr, None), ("name_size", size, None),
                ("offset", word_ptr, None),
            )),
        )
    elif is_library and name == "libscefios2.prx":
        # The va_list initializers use gp_offset 8 for printf and 24 for the buffer formatters.
        format_only = (("format", char_ptr, None),)
        buffer_format = (("buffer", char_ptr, None), ("size", UnsignedLongDataType.dataType, None), *format_only)
        signatures = (
            (0x010014F0, void, True, format_only),
            (0x010083E0, void, True, buffer_format),
            (0x0101D330, void, True, buffer_format),
            (0x0103A600, byte, True, buffer_format),  # AL contains the success flag.
            (0x0103A6F0, byte, True, buffer_format),
        )
    elif not is_library:
        # The va_list initializers at 01243e73 and 01263a2b set gp_offset to 32 and 8.
        fmt = (("format", char_ptr, None),)
        buffer_format = (("buffer", char_ptr, None), ("size", UnsignedLongDataType.dataType, None), *fmt)
        vector_output = (("input", Undefined.getUndefinedDataType(16), "XMM0"),
                         ("output", PointerDataType(), "RSI"))
        signatures = (
            (0x01243DA0, byte, True, (
                ("param_1", char_ptr, None), ("param_2", uint, None),
                ("param_3", byte, None), ("format", char_ptr, None),
            )),
            (0x01263990, void, True, fmt),
            # gp_offset at 01263b2b, 01263cae, 0127a535 and 012e44fc.
            (0x01263A90, void, True, fmt),
            (0x01263C30, void, True, buffer_format),
            (0x0127A470, byte, True, (("level", uint, None), *fmt)),
            (0x012E4460, byte, True, buffer_format),
            # 01244aae saves RSI and 01244ab1 saves EDI. 01244bd7 forwards them and returns EAX.
            (0x01244AA0, uint, False, (
                ("mode", uint, "EDI"), ("table", PointerDataType(uint), "RSI"),
            )),
            # 012a073a sets RDI/EDX/RCX for this call. 0129fcaa returns the count in EAX.
            (0x0129F640, uint, False, (
                ("state", PointerDataType(), "RDI"), ("count", uint, "EDX"),
                ("buffers", PointerDataType(PointerDataType()), "RCX"),
            )),
            # These vector helpers read XMM0 and write through RSI without reading an incoming RDI.
            *((entry, void, False, vector_output) for entry in (0x01190760, 0x011907D0, 0x01190960, 0x01190AE0)),
        )
    else:
        return
    source = SourceType.ANALYSIS
    for entry, return_type, variadic, params in signatures:
        function = functions.getFunctionAt(address(entry))
        if function is None or function.getSignatureSource() != SourceType.DEFAULT:
            continue
        if is_library and name == "libc.prx":
            function.setCallingConvention(program.getCompilerSpec().getDefaultCallingConvention().getName())
        mode = (Function.FunctionUpdateType.CUSTOM_STORAGE if any(register for _, _, register in params)
                else Function.FunctionUpdateType.DYNAMIC_STORAGE_FORMAL_PARAMS)
        variables = ArrayList()
        for name, data_type, register in params:
            if register is None:
                variables.add(ParameterImpl(name, data_type, program, source))
            else:
                variables.add(ParameterImpl(name, data_type, program.getRegister(register), program, source))
        function.setReturnType(return_type, source)
        function.replaceParameters(variables, mode, False, source)
        function.setVarArgs(variadic)


def demangle_functions(program, functions, monitor):
    from ghidra.app.util.demangler import DemangledException
    from ghidra.app.util.demangler.gnu import GnuDemangler
    from ghidra.program.model.symbol import SourceType

    demangler = GnuDemangler()
    options = demangler.createDefaultOptions()
    options.setDoDisassembly(False)
    count = 0
    for function in functions:
        if function.isThunk():
            target = function.getThunkedFunction(True)
            if target.isExternal():
                function = target
        name = str(function.getName())
        if not name.startswith("_Z") or function.getSymbol().getSource() == SourceType.USER_DEFINED:
            continue
        address = function.getEntryPoint()
        try:
            symbol = demangler.demangle(demangler.createMangledContext(name, options, program, address))
        except DemangledException:
            continue
        if symbol is not None and symbol.applyTo(program, address, options, monitor):
            count += 1
    return count


def recover_prx_code(program, monitor):
    from ghidra.app.cmd.disassemble import DisassembleCommand
    from ghidra.app.plugin.core.analysis import AutoAnalysisManager
    from ghidra.app.plugin.exceptionhandlers.gcc.sections import EhFrameSection
    from ghidra.program.model.address import AddressSet

    memory = program.getMemory()
    text = memory.getBlock(".text.recovered") or memory.getBlock(".text")
    if text is None or not text.isExecute() or text.getEnd().next() is None:
        return
    data = memory.getBlock(text.getEnd().next())
    if data is None or data.isExecute() or str(data.getName()) not in (".rodata", ".rodata.split"):
        return
    # Orbis SELF loading can place code after the import trampolines in .rodata.
    # Unwind records supply code ranges without treating the real read-only data as instructions.
    start = data.getStart()
    ranges = []
    if str(text.getName()) == ".text":
        ranges = [region.getRange() for region in EhFrameSection(monitor, program).analyze(0)]
        ranges = [r for r in ranges if data.contains(r.getMinAddress()) and data.contains(r.getMaxAddress())]
    end = max((r.getMaxAddress() for r in ranges), default=None)

    # The ELF finalizer can sit immediately after the last unwind range and has its own entry symbol.
    fini = program.getSymbolTable().getGlobalSymbols("_DT_FINI")
    if len(fini) == 1:
        address = fini[0].getAddress()
        if data.contains(address) and (end is None or address > end):
            data.setExecute(True)
            try:
                command = DisassembleCommand(address, AddressSet(address, data.getEnd()), True)
                command.enableCodeAnalysis(False)
                if not command.applyTo(program, monitor):
                    raise RuntimeError(f"{address}: {command.getStatusMsg()}")
                end = command.getDisassembledAddressSet().getMaxAddress()
            finally:
                data.setExecute(False)
    if end is None:
        return
    split = end != data.getEnd()
    if split:
        memory.split(data, end.next())
    code = memory.getBlock(start)
    code.setName(".text.recovered" if ranges else ".text.fini")
    code.setExecute(True)
    if split:
        memory.getBlock(end.next()).setName(".rodata")

    listing = program.getListing()
    area = AddressSet(start, end)
    seeds = AddressSet()
    for entry in chain((r.getMinAddress() for r in ranges),
                       (f.getEntryPoint() for f in program.getFunctionManager().getFunctions(area, True))):
        if listing.getInstructionAt(entry) is None:
            seeds.add(entry, entry)
    if not seeds.isEmpty():
        DisassembleCommand(seeds, area, True).applyTo(program, monitor)
    analysis = AutoAnalysisManager.getAnalysisManager(program)
    analysis.reAnalyzeAll(area)
    analysis.startAnalysis(monitor)
    monitor.checkCancelled()
    progress(f"Recovered PRX code at {start}..{end} using {len(ranges)} unwind ranges")


def export_program(program, args, output):
    from ghidra.app.decompiler import DecompInterface
    from ghidra.program.model.listing import Library
    from ghidra.util.task import TaskMonitorAdapter
    from java.lang import Runtime

    space = program.getAddressFactory().getDefaultAddressSpace()
    address = space.getAddress
    manager = program.getFunctionManager()
    local_functions = {
        f.getEntryPoint().getOffset(): f for f in manager.getFunctions(True)
        if f.getEntryPoint().getAddressSpace() == space
    }
    listing = program.getListing()
    functions = {va for va, f in local_functions.items() if listing.getInstructionAt(f.getEntryPoint())}
    stubs = local_functions.keys() - functions
    module = Path(args.program)
    is_library = module.suffix.lower() == ".prx"
    probes = () if is_library else (args.constructor, args.initializer)
    if program.getDefaultPointerSize() != 8 or program.getLanguage().isBigEndian():
        raise ValueError("Expected a 64-bit little-endian GOW3 program")
    if probes:
        for va in (*probes, args.registrar):
            if va not in functions:
                raise ValueError(f"{va:08x}: expected function entry is absent from the project")

    available = min(os.process_cpu_count() or 1, Runtime.getRuntime().availableProcessors())
    workers = args.jobs or available
    monitor = TaskMonitorAdapter(True)
    local = threading.local()
    interfaces = []

    def initialize():
        interface = DecompInterface()
        interfaces.append(interface)
        if not interface.openProgram(program):
            raise RuntimeError(interface.getLastMessage())
        local.decompiler = interface

    def inspect(entry):
        function = local_functions[entry]
        high = decompile(local.decompiler, function, monitor).getHighFunction()
        names = registrations(program, high, address(args.registrar), address) if entry in callers else {}
        layout = None
        if entry in candidates:
            layout = recover_layout(program, function, high, candidates[entry], monitor)
        return layout, names

    def section(entry):
        function = local_functions[entry]
        if entry in functions:
            code = decompile(local.decompiler, function, monitor).getDecompiledFunction().getC()
        else:
            imported = function.isThunk() or isinstance(function.getParentNamespace(), Library)
            comment = "Imported symbol without an instruction body."
            if is_library and not imported:
                comment = "Function entry has no disassembled instructions."
            code = f"/* {comment} */\n{function.getPrototypeString(False, False)};"
        label = re.sub(r"\s+", "_", str(function.getName()))
        parent = function.getParentNamespace()
        namespace = "global" if parent.isGlobal() else str(parent.getName(True)).replace("::", "\\")
        library = import_libraries.get(entry)
        if library and namespace.partition("\\")[0] != library:
            namespace = library if parent.isGlobal() else f"{library}\\{namespace}"
        return (
            f"/* ==========================================================\n"
            f" * Function: {label}\n * Entry: {entry:08x}\n"
            f" * Namespace: {namespace}\n"
            f" * ========================================================== */\n{str(code).strip()}\n\n"
        )

    def parallel(operation, entries):
        def run(entry):
            monitor.checkCancelled()
            try:
                return operation(entry)
            except Exception as error:
                if not monitor.isCancelled():
                    progress(f"{entry:08x}: {error}")
                    monitor.cancel()
                raise

        return executor.map(run, entries, buffersize=2 * workers)

    progress(f"{len(functions)} functions with instructions, {len(stubs)} import stubs; "
             f"{workers} decompiler workers")
    callers = set() if is_library else set(referencing_functions(program, address(args.registrar), lambda ref: ref.isCall()))
    if probes and args.initializer not in callers:
        raise ValueError(f"{args.initializer:08x}: no call to registrar {args.registrar:08x}")
    progress("Scanning initialized data blocks for referenced vtables")
    candidates = scan_vtables(program, space, local_functions)
    if probes and args.constructor not in candidates:
        raise ValueError(f"{args.constructor:08x}: no reference to a plausible vtable")
    discovery = list(dict.fromkeys((*probes, *sorted((candidates.keys() | callers) & functions))))
    progress(f"Analyzing {len(discovery)} functions with constructor or registrar evidence")

    transaction = program.startTransaction("Export recovered GOW3 layouts")
    executor = ThreadPoolExecutor(max_workers=workers, initializer=initialize)
    try:
        resolve_imports(program, monitor)
        progress("Resolved import names and libraries using GhidraOrbis")
        # The GNU demangler can move a thunk's symbol outside its import library.
        import_libraries = {
            va: str(parent.getName()) for va, function in local_functions.items()
            if function.isThunk() and isinstance(parent := function.getParentNamespace(), Library)
        }
        demangled = demangle_functions(program, local_functions.values(), monitor)
        progress(f"Demangled {demangled} C++ symbols")
        applied = apply_libc_signatures(program, (local_functions[va] for va in sorted(stubs)), args.ghidra, monitor)
        progress(f"Applied {applied} signatures from Ghidra's libc data archive")
        fios = apply_fios_signatures(program, local_functions.values(), is_library, monitor)
        if fios:
            progress(f"Applied {fios} signatures verified against libSceFios2.prx")
        apply_verified_abi(program, is_library)
        start = time.perf_counter()
        recover_signatures(program, (local_functions[va] for va in sorted(functions)), monitor)
        progress(f"Signature analysis complete in {time.perf_counter() - start:.2f}s")
        start = time.perf_counter()
        probe_results = tuple(parallel(inspect, probes))
        reference_handlers = {}
        if probe_results:
            layout, _ = probe_results[0]
            _, reference_handlers = probe_results[1]
            if layout is None or not reference_handlers:
                raise ValueError("The reference constructor layout or registration names did not resolve")
            progress(f"Reference check passed: {layout[1].getName()} and {len(reference_handlers)} handlers")
        recovered, handlers = [], defaultdict(set)
        results = chain(probe_results, parallel(inspect, discovery[len(probes):]))
        for index, (layout, names) in enumerate(results, 1):
            if layout:
                recovered.append(layout)
            for va, aliases in names.items():
                handlers[va].update(aliases)
            if index % 100 == 0:
                progress(f"Discovery: {index}/{len(discovery)}")
        layouts = apply_recovery(program, recovered, handlers)
        progress(f"Recovered {len(layouts)} partial layouts and {len(handlers)} named handler candidates "
                 f"in {time.perf_counter() - start:.2f}s")
        for interface in interfaces:
            interface.flushCache()

        entries = sorted(local_functions)
        if args.limit is not None and args.limit < len(entries):
            required = list(dict.fromkeys((*probes, *sorted(reference_handlers), *sorted(stubs)[:1])))[:args.limit]
            remaining = sorted(local_functions.keys() - required)
            count = args.limit - len(required)
            # Space the sample across the full address-ordered catalog.
            stride_denominator = max(1, count - 1)
            sample = [remaining[i * (len(remaining) - 1) // stride_denominator] for i in range(count)]
            entries = sorted(required + sample)
        progress(f"Writing {len(entries)} functions with {workers} workers")
        start = time.perf_counter()
        filename = module.with_suffix(".c").name if is_library else ("gow3.c" if args.all else "all_decompiled.c")
        with (output / filename).open("w", encoding="utf-8", newline="\n") as stream:
            for index, code in enumerate(parallel(section, entries), 1):
                stream.write(code)
                if index % 250 == 0:
                    progress(f"Decompiled: {index}/{len(entries)}")
        header = "#pragma once\n#include <stdint.h>\n\n#pragma pack(push, 1)\n"
        header += "\n".join(render_layout(layout) for layout in layouts.values())
        (output / "types.h").write_text(header + "#pragma pack(pop)\n", encoding="utf-8", newline="\n")
        progress(f"Export complete: {len(entries)} functions and {len(layouts)} layouts "
                 f"in {time.perf_counter() - start:.2f}s ({len(interfaces)} workers active)")
    finally:
        monitor.cancel()
        executor.shutdown(cancel_futures=True)
        for interface in interfaces:
            interface.dispose()
        program.endTransaction(transaction, False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ghidra", type=Path, required=True)
    parser.add_argument("--project", type=Path, required=True, help="Ghidra .gpr containing the analyzed program")
    parser.add_argument("--program", default="/eboot.bin", help="Project path of the EBOOT or PRX")
    parser.add_argument("--constructor", type=lambda value: int(value, 16), default=0x01051950)
    parser.add_argument("--initializer", type=lambda value: int(value, 16), default=0x0112C930)
    parser.add_argument("--registrar", type=lambda value: int(value, 16), default=0x0117F1C0)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--all", action="store_true", help="Export functions and imported symbol declarations")
    mode.add_argument("--limit", type=int, help="Run full type discovery, then cap the number of C sections")
    parser.add_argument("--jobs", type=int, help="Decompiler workers (defaults to available CPUs)")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    if args.jobs is not None and args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.limit is not None and args.limit < 2:
        parser.error("--limit must be at least 2")
    if args.constructor == args.initializer:
        parser.error("--constructor and --initializer must be distinct")
    if not args.project.is_file() or args.project.suffix.lower() != ".gpr":
        parser.error("--project must be an existing Ghidra .gpr file")
    if not (args.ghidra / "Ghidra" / "application.properties").is_file():
        parser.error("--ghidra must be the Ghidra installation directory")
    if args.output.exists():
        parser.error("--output must be a new directory")
    if sys.version_info < (3, 14) or sys._is_gil_enabled():
        parser.error("Run with Ghidra's CPython 3.14 free-threaded environment")

    progress(f"Starting Ghidra with Python {sys.version.split()[0]}")
    launcher = pyghidra.HeadlessPyGhidraLauncher(install_dir=args.ghidra)
    launcher.add_vmargs(f"-Dcpu.core.override={args.jobs or os.process_cpu_count() or 1}")
    launcher.start()
    if sys._is_gil_enabled():
        raise RuntimeError("The GIL was enabled after JVM initialization")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".ghidra-export-", dir=args.output.parent) as staging:
        output = Path(staging)
        with pyghidra.open_project(args.project.parent, args.project.stem) as project:
            with pyghidra.program_context(project, args.program) as program:
                transaction = program.startTransaction("Prepare GOW3 export")
                try:
                    if Path(args.program).suffix.lower() == ".prx":
                        recover_prx_code(program, pyghidra.task_monitor())
                    export_program(program, args, output)
                finally:
                    program.endTransaction(transaction, False)
        output.rename(args.output)


if __name__ == "__main__":
    main()
