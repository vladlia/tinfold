; Comments
(line_comment) @comment
(block_comment) @comment

; Literals
(string_literal) @string
(raw_string_literal) @string
(escape_sequence) @string.escape
(lexeme_literal) @string.special
(byte_literal) @string.special
(byte_string_literal) @string.special
(char_literal) @string.special
(integer_literal) @number
(float_literal) @number.float
(boolean_literal) @boolean
(none_literal) @constant.builtin

; Attributes and directives
(function_tag) @attribute
(parameter "@ast" @attribute)
"@has_feature" @function.builtin
"@splice" @function.builtin
"@internals" @attribute
"@cast" @function.builtin
"@import" @function.builtin
"@field" @function.builtin
"@variant" @function.builtin
(intrinsic_identifier) @function.builtin

; Labels and storage tags
(label) @label
(storage_tag
  name: (identifier) @label)
(storage_parameters
  (identifier) @label)
(call_scope
  name: (identifier) @label)

; Module, import, alias
(module_declaration
  name: (_) @module)
(import_declaration
  alias: (identifier) @module)

; Flow declarations and rules
(tensor_fusion ["tensor" "fuse" "yield"] @keyword)
(tensor_expression "tensor" @keyword)
(tensor_expression "reduce" @keyword)
(tensor_hint name: (identifier) @function)
(tensor_operation name: (identifier) @function)

(flow_body "flow" @keyword)
(flow_relation "rel" @keyword)
(flow_relation name: (identifier) @property)
(flow_index "index" @keyword)
(flow_index relation: (identifier) @property)
(flow_index column: (identifier) @property)
(flow_rule name: (identifier) @function)
(flow_named_atom name: (identifier) @function)
":-" @operator

; Declarations
(function_declaration
  name: (identifier) @function)
(trait_method_signature
  name: (identifier) @function)

(type_declaration
  name: (identifier) @type)
(associated_type_declaration
  name: (identifier) @type)
(associated_type_binding
  name: (identifier) @type)

(const_declaration
  name: (identifier) @constant)

(struct_field
  name: (identifier) @property)
(enum_variant
  name: (identifier) @constant)
(pattern_field
  name: (identifier) @property)
(pattern_field
  binding: (identifier) @variable)
(struct_variant_pattern
  path: (name_path (identifier) @type))
(struct_variant_pattern
  variant: (identifier) @constant)
(struct_expression
  variant: (identifier) @constant)
(error_variant
  name: (identifier) @constant)

; Type parameters and types
(type_parameter
  name: (identifier) @type)
(const_type_parameter
  name: (identifier) @constant)
(named_type
  name: (name_path
    (identifier) @type))
(struct_expression
  name: (name_path
    (identifier) @type))
(let_unpack_statement
  type: (identifier) @type)
(if_statement
  type: (identifier) @type)
(if_expression
  type: (identifier) @type)
(for_statement
  type: (identifier) @type)
(comptime_if_statement
  type: (identifier) @type)
(comptime_if_expression
  type: (identifier) @type)
(comptime_if_match_arm
  type: (identifier) @type)
(comptime_if_field_initializer
  type: (identifier) @type)
(impl_declaration
  trait: (name_path
    (identifier) @type))
(trait_bounds
  (name_path
    (identifier) @type))

; Built-in primitive and standard library types
((identifier) @type.builtin
  (#any-of? @type.builtin
    "u8" "u16" "u32" "u64" "usize"
    "i8" "i16" "i32" "i64" "isize"
    "f32" "f64" "bool" "char" "str" "any" "void" "Workers"
    "Self" "Slice" "VecBuffer" "Map" "Set" "Queue" "ChunkedBuffer" "RingBuf"
    "Atomic" "Worker" "Channel" "Sender" "Receiver" "Mutex" "Guard"
    "Copy" "Drop" "Iter" "Iterable" "AllocErr" "IoErr" "TypeId" "TypeInfo"))

; Parameters and fields
(parameter
  name: (identifier) @variable.parameter)
(closure_parameter
  name: (identifier) @variable.parameter)
(field_initializer
  name: (identifier) @property)
(member_expression
  field: (identifier) @property)

; Calls
(call_expression
  function: (identifier) @function)
(call_expression
  function: (member_expression
    field: (identifier) @function))
(call_expression
  function: (index_expression
    target: (identifier) @function))
(call_expression
  function: (index_expression
    target: (member_expression
      field: (identifier) @function)))

; Patterns
(wildcard_pattern) @variable.builtin
(variant_pattern
  binding: (identifier) @variable)
(type_pattern
  binding: (identifier) @variable)

; Keywords
(visibility) @keyword
[
  "module"
  "import"
  "alias"
  "enable"
  "type"
  "struct"
  "enum"
  "is"
  "error"
  "trait"
  "impl"
  "for"
  "fun"
  "const"
  "comptime"
  "priv"
  "let"
  "with"
  "arena"
  "heap"
  "defer"
  "return"
  "if"
  "else"
  "in"
  "match"
  "or"
  "break"
  "continue"
  "where"
  "outlives"
  "proven"
] @keyword

; Operators
[
  ":="
  "="
  "+="
  "-="
  "*="
  "/="
  "%="
  "&="
  "|="
  "^="
  "<<="
  ">>="
  "->"
  "<="
  ">="
  "=="
  "!="
  "<"
  ">"
  "&&"
  "||"
  "+"
  "-"
  "*"
  "/"
  "%"
  "&"
  "&!"
  "|"
  "^"
  "~"
  "<<"
  ">>"
  "!"
  "?"
  ".."
  "..="
] @operator

; Punctuation
[
  "("
  ")"
  "["
  "]"
  "{"
  "}"
] @punctuation.bracket

[
  ","
  ";"
  ":"
  "."
] @punctuation.delimiter
