(function_declaration
  (visibility)? @context
  "fun" @context
  name: (identifier) @name) @item

(type_declaration
  (visibility)? @context
  "type" @context
  name: (identifier) @name) @item

(const_declaration
  (visibility)? @context
  "const" @context
  name: (identifier) @name) @item

(impl_declaration
  "impl" @context
  trait: (name_path) @name
  ("[" @context item_type: (_) @name "]" @context)?
  "for" @context
  target: (_) @name) @item

(trait_method_signature
  "fun" @context
  name: (identifier) @name) @item

(associated_type_declaration
  "type" @context
  name: (identifier) @name) @item

(associated_type_binding
  "type" @context
  name: (identifier) @name) @item

(struct_field
  name: (identifier) @name) @item

(enum_variant
  name: (identifier) @name) @item

(error_variant
  name: (identifier) @name) @item
