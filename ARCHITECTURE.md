# Velori architecture

## Storage and access

`Document` owns a heap-pinned `DocumentStorage`. Each `Node` identifies this storage and a tape index. The 16-byte tape records hold source offsets, subtree boundaries, and arena flags. Large spans use an overflow table. Materialized strings use a document arena, and ordinary slices point into the input bytes. Moving the owner updates the facade pointer while preserving storage and tape identities.

`TapeBuilder` writes containers in preorder and patches their exclusive end index after their last child. A parse into a reusable document replaces the previous tape, so callers must release handles before reparsing. Concurrent readers can use a sealed document while its owner and the underlying input stay fixed.

## Reader paths

All DOM readers emit the same tape. Input grammars are owned by the format readers. JSON also has a typed reader that consumes the JSON cursor directly.

JSON DOM and typed serde accept the same RFC 8259 numeric spelling. When constructing a `Format::Json` tape through `TapeBuilder`, use valid JSON numeric tokens for numeric leaves.

| Format | Syntax path | Semantic output |
| --- | --- | --- |
| JSON | Highway indexes punctuation, quoted spans, and scalar starts. One input reader handles BOM, UTF-8 and root framing. The JSON cursor owns member boundaries, depth and delimiter matching. | The same iterative walk emits the DOM or validates values, including unknown fields in the typed reader. Typed readers use that cursor to fill C++ containers and fields, and both serde paths share JSON scalar conversion. |
| XML | Native DOM, pull and stream readers share the XML character checks and markup lexer. The stream reader tracks document position across chunks. The strict start-tag lexer reads names and attributes in one pass. The native DTD processor handles declarations, encoded input, and internal DTD subsets within bounded expansion budgets. | Element and text spans share the tape. Literal whitespace in attribute values normalizes before character references are interpreted. Attribute names use packed 8-byte prefixes with exact comparison for longer matches. |
| TOML | A thread-local vector pools 32-byte build records. Dotted keys are consumed one segment at a time, and only wide tables use the thread-local hash index. Logical edges stay editable until the table grammar has resolved them. | One preorder pass emits the finalized tree. Table-state checks distinguish implicit, explicit, dotted and inline tables from arrays of tables. |
| YAML | SIMD line masks drive direct tape emission for plain block mappings and shallow sequences of plain records. A native zero-dependency YAML 1.2 Core Schema graph engine covers directives, block/flow collections, anchors, aliases, and merge keys. | Both engines share Core Schema resolution. A temporary graph tracks anchors and merge precedence and bounds expansion when building the tape. |
| INI and dotenv | Line or assignment readers implement the declared reference dialects. | Typed config scalars use the shared tape, and quoted keys or values use arena storage where needed. |

## Writer paths

Reflection dispatch uses a compile-time key map. Sequence and string-map concepts admit containers by their operations. The JSON string writer formats floating-point values with `std::to_chars`, retaining a decimal marker where required to preserve a floating-point type in the wire format.

When writing into a caller's string, `ByteSink` takes a reusable thread-local buffer. Source views continue to read the original destination while the writer grows the alternate buffer. Completion swaps the buffers. Independent threads reuse separate buffers.

## Validation scope

The conformance driver records syntax acceptance and, where provided, compares typed values. The W3C run distinguishes tests that require external entities from those that can run with no resolver. YAML tests distinguish corpus acceptance and exact JSON comparisons within the representable document model. The certification log records compilers, launch conditions and peer benchmark versions.
