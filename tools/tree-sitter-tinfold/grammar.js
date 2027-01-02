/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

const PREC = {
  OR_FALLBACK: 1,
  LOGIC_OR: 2,
  LOGIC_AND: 3,
  COMPARE: 4,
  BIT_OR: 5,
  BIT_XOR: 6,
  BIT_AND: 7,
  SHIFT: 8,
  ADD: 9,
  MUL: 10,
  UNARY: 11,
  POSTFIX: 12,
  CALL: 12,
};

const CONTEXTUAL_KEYWORDS = [
  'module',
  'alias',
  'enable',
  'where',
  'outlives',
  'proven',
  'arena',
  'heap',
  'tensor',
  'reduce',
  'fuse',
  'yield',
];

function commaSep1(rule) {
  return seq(rule, repeat(seq(',', rule)), optional(','));
}

function commaSep(rule) {
  return optional(commaSep1(rule));
}

// Restrict the bare form so f(args) @[body] stays a single call. As in
// ordinary calls, an ambiguous name[T] can also parse as an index.
function callExpression($, expression, member, index) {
  const literal = field('trailing_lexeme', $.lexeme_literal);
  const callee = field('function', expression);
  const typeArgs = field('type_arguments', $.type_arguments);
  const bare = choice($._ident_or_quoted, $.absolute_identifier, $.intrinsic_identifier, member, index);
  return prec(
    PREC.CALL,
    choice(
      seq(
        callee,
        optional(typeArgs),
        field('arguments', $.argument_list),
        optional(field('scope', $.call_scope)),
        optional(choice(field('trailing_closure', $.trailing_closure), literal))
      ),
      seq(field('function', bare), literal),
      seq(callee, typeArgs, literal)
    )
  );
}

module.exports = grammar({
  name: 'tinfold',

  externals: ($) => [$.block_comment, $.lexeme_literal, $.raw_string_literal],

  extras: ($) => [/\s/, $.line_comment, $.block_comment],

  word: ($) => $.identifier,

  conflicts: ($) => [
    [$._ident, $.tensor_expression],
    [$._ident, $.tensor_expression, $.tensor_fusion],
    [$.tensor_expression],
    [$.name_path, $.absolute_identifier],
    [$.name_path, $._primary_expression],
    [$.call_expression],
    [$._call_expression_no_struct],
    [$.cast_expression],
    [$.if_expression, $.comptime_if_expression],
    [$.comptime_variant_pattern],
    [$.named_type, $._variant_path],
    [$.name_path],
    [$._is_pattern],
    [$.variant_pattern],
    [$._variant_path],
  ],

  rules: {
    source_file: ($) =>
      seq(optional($.module_declaration), repeat($._declaration)),

    // -----------------------------------------------------------------------
    // Top-level declarations
    // -----------------------------------------------------------------------

    module_declaration: ($) =>
      seq('module', field('name', $._ident_or_quoted)),

    _declaration: ($) =>
      choice(
        $.feature_declaration,
        $.enable_declaration,
        $.import_declaration,
        $.alias_declaration,
        $.type_declaration,
        $.const_declaration,
        $.impl_declaration,
        $.function_declaration,
        $.legacy_binding_declaration
      ),

    enable_declaration: ($) => seq('enable', '@internals'),

    import_declaration: ($) =>
      seq(
        'import',
        optional(field('alias', $._ident)),
        field('path', $.string_literal)
      ),

    alias_declaration: ($) =>
      seq(
        optional(field('visibility', $.visibility)),
        'alias',
        field('destination', $.name_path),
        '=',
        field('target', $.name_path)
      ),

    visibility: (_) => 'pub',

    feature_declaration: ($) =>
      seq(
        'comptime', 'if', '@has_feature', '(', $.string_literal, ')',
        '{', repeat($.function_declaration), '}',
        optional(seq('else', '{', repeat($.function_declaration), '}'))
      ),

    function_tag: (_) => choice('@inline', '@cold', '@internal', '@ast'),

    function_declaration: ($) =>
      seq(
        repeat($.function_tag),
        optional(field('visibility', $.visibility)),
        'fun',
        field('name', $._ident),
        optional(field('type_parameters', $.type_parameters)),
        optional(field('storage_parameters', $.storage_parameters)),
        field('parameters', $.parameter_list),
        optional(field('return_type', $.return_type)),
        optional(field('where_clause', $.where_clause)),
        field('body', $.block)
      ),

    return_type: ($) =>
      prec.right(
        seq(
          '->',
          field('type', $._base_type),
          optional(field('storage_tag', $.storage_tag)),
          optional(seq('!', field('error_type', $._base_type)))
        )
      ),

    where_clause: ($) =>
      seq(
        'where',
        field('lhs', $._ident),
        optional(seq('.', field('assoc', $._ident))),
        field('relation', choice('==', 'outlives')),
        field('rhs', $._ident)
      ),

    type_parameters: ($) =>
      seq('[', commaSep1(choice($.const_type_parameter, $.type_parameter)), ']'),

    const_type_parameter: ($) =>
      seq('const', field('name', $._ident), ':', field('type', $._type)),

    type_parameter: ($) =>
      seq(
        field('name', $._ident),
        optional(seq(':', field('bounds', $.trait_bounds)))
      ),

    trait_bounds: ($) =>
      seq($.name_path, repeat(seq('+', $.name_path))),

    storage_parameters: ($) => seq('<', commaSep1($._ident), '>'),

    parameter_list: ($) => seq('(', commaSep($.parameter), ')'),

    parameter: ($) =>
      seq(
        optional('@ast'),
        field('name', $._ident),
        ':',
        field('type', $._base_type),
        optional(field('storage_tag', $.storage_tag)),
        optional(seq('!', field('error_type', $._base_type)))
      ),

    type_declaration: ($) =>
      seq(
        optional(field('visibility', $.visibility)),
        'type',
        field('name', $._ident),
        optional(field('type_parameters', $.type_parameters)),
        optional(field('storage_parameters', $.storage_parameters)),
        field('body', $._type_body)
      ),

    _type_body: ($) =>
      choice(
        $.flow_body,
        $.struct_body,
        $.enum_body,
        $.error_body,
        $.trait_body,
        $.type_alias_body
      ),

    type_alias_body: ($) => seq('=', field('target', $._type), ';'),

    flow_body: ($) =>
      seq('flow', '{', repeat1(choice($.flow_relation, $.flow_index, $.flow_rule)), '}'),

    flow_relation: ($) =>
      seq(
        optional(field('visibility', $.visibility)),
        field('kind', choice('in', 'rel')),
        field('name', $._ident),
        choice(seq(':', field('type', $._type)), seq('{', repeat1($.variant_field), '}')),
        ';'
      ),

    flow_index: ($) =>
      seq('index', field('relation', $._ident), '(', commaSep1(field('column', $._ident)), ')', ';'),

    // The contextual words may themselves name rule heads.
    flow_rule: ($) =>
      seq(
        field('name', choice($._ident, alias('rel', $.identifier), alias('index', $.identifier))),
        choice($.argument_list, $.flow_fields),
        ':-',
        commaSep1(choice($.flow_named_atom, $._cond_expression)),
        ';'
      ),

    flow_named_atom: ($) =>
      seq(optional('!'), field('name', $._ident), $.flow_fields),

    flow_fields: ($) => seq('{', commaSep(choice($.field_initializer, '..')), '}'),

    struct_body: ($) => seq('struct', '{', repeat($.struct_field), '}'),

    struct_field: ($) =>
      seq(
        optional(field('visibility', 'priv')),
        field('name', $._ident),
        ':',
        field('type', $._type),
        optional(field('storage_tag', $.storage_tag)),
        ';'
      ),

    variant_field: ($) =>
      seq(
        field('name', $._ident),
        ':',
        field('type', $._type),
        optional(field('storage_tag', $.storage_tag)),
        ';'
      ),

    enum_body: ($) =>
      seq(
        'enum',
        optional(seq('[', field('repr', $._type), ']')),
        '{',
        repeat1($.enum_variant),
        '}'
      ),

    enum_variant: ($) =>
      seq(
        field('name', $._ident),
        choice(
          seq(
            optional(seq(':', field('payload', $._type))),
            optional(seq('=', field('value', $._expression))),
            ';'
          ),
          seq(
            '{',
            repeat1(alias($.variant_field, $.struct_field)),
            '}',
            choice(seq('=', field('value', $._expression), ';'), optional(';'))
          )
        )
      ),

    error_body: ($) => seq('error', '{', repeat($.error_variant), '}'),

    error_variant: ($) =>
      choice(
        seq(field('name', $._ident), '{', repeat1(alias($.variant_field, $.struct_field)), '}', optional(';')),
        seq(field('name', $._ident), optional(seq(':', field('payload', $._type))), ';'),
      ),

    trait_body: ($) =>
      seq(
        'trait',
        '{',
        repeat(choice($.associated_type_declaration, $.trait_method_signature)),
        '}'
      ),

    associated_type_declaration: ($) =>
      seq(
        'type',
        field('name', $._ident),
        optional(seq(':', field('bound', $.name_path))),
        ';'
      ),

    trait_method_signature: ($) =>
      seq(
        'fun',
        field('name', $._ident),
        field('parameters', $.parameter_list),
        optional(
          seq(
            '->',
            field('return_type', $._base_type),
            optional(field('storage_tag', $.storage_tag)),
            optional(seq('!', field('error_type', $._base_type)))
          )
        ),
        ';'
      ),

    impl_declaration: ($) =>
      seq(
        'impl',
        optional(field('type_parameters', $.type_parameters)),
        optional(field('storage_parameters', $.storage_parameters)),
        field('trait', $.name_path),
        optional(seq('[', field('item_type', $._type), ']')),
        'for',
        field('target', $._base_type),
        optional(field('storage_tag', $.storage_tag)),
        '{',
        repeat(choice($.associated_type_binding, $.function_declaration)),
        '}'
      ),

    associated_type_binding: ($) =>
      seq('type', field('name', $._ident), '=', field('type', $._type), ';'),

    const_declaration: ($) =>
      seq(
        optional(field('visibility', $.visibility)),
        'const',
        field('name', $._ident),
        ':',
        field('type', $._type),
        optional(field('storage_tag', $.storage_tag)),
        '=',
        field('value', $._expression),
        ';'
      ),

    legacy_binding_declaration: ($) =>
      seq(
        field('name', $._ident),
        optional(field('type_parameters', $.type_parameters)),
        '<=',
        choice(
          seq('@import', '(', field('path', $.string_literal), ')', ';'),
          field('body', $._type_body)
        )
      ),

    // -----------------------------------------------------------------------
    // Types
    // -----------------------------------------------------------------------

    _type: ($) => choice($.result_type, $._base_type),

    result_type: ($) =>
      prec.right(
        seq(
          field('ok', $._base_type),
          '!',
          field('err', $._base_type)
        )
      ),

    _base_type: ($) =>
      choice(
        $.optional_type,
        $.function_type,
        $.reference_type,
        $.dyn_type,
        $.tuple_type,
        $.parenthesized_type,
        $.array_type,
        $.named_type
      ),

    optional_type: ($) => prec.right(seq('?', field('inner', $._base_type))),

    reference_type: ($) =>
      prec.right(
        seq(
          field('kind', choice('&!', '&')),
          optional(field('storage_tag', $.storage_tag)),
          choice(
            prec(1, seq('dyn', field('inner', $.named_type))),
            field('inner', $._base_type)
          )
        )
      ),

    dyn_type: ($) =>
      prec(
        1,
        seq(
          'dyn',
          field('storage_tag', $.storage_tag),
          field('inner', $.named_type)
        )
      ),

    function_type: ($) =>
      prec.right(
        seq(
          'fun',
          optional(field('storage_tag', $.storage_tag)),
          '(',
          commaSep($._type),
          ')',
          optional(field('return_type', $.return_type))
        )
      ),

    parenthesized_type: ($) => seq('(', $._type, optional(field('storage_tag', $.storage_tag)), ')'),

    tuple_type: ($) =>
      seq('(', $._type, ',', optional(commaSep1($._type)), ')'),

    array_type: ($) =>
      seq(
        '[',
        field('element', $._type),
        ';',
        field('length', $._expression),
        ']'
      ),

    named_type: ($) =>
      seq(
        field('name', $.name_path),
        optional(seq(field('type_arguments', $.type_arguments), optional(seq('.', field('variant', $._ident)))))
      ),

    type_arguments: ($) => seq('[', commaSep1($._type_arg), ']'),

    _type_arg: ($) =>
      choice(
        seq($._type, optional(field('storage_tag', $.storage_tag))),
        prec.dynamic(-1, $._expression)
      ),

    storage_tag: ($) => seq('<', commaSep1(field('name', $._ident)), '>'),

    name_path: ($) =>
      seq(
        optional('.'),
        $._ident_or_quoted,
        repeat(seq('.', $._ident_or_quoted))
      ),

    // -----------------------------------------------------------------------
    // Statements
    // -----------------------------------------------------------------------

    block: ($) => seq('{', repeat($._statement), '}'),

    _statement: ($) =>
      choice(
        $.block,
        $.variable_declaration,
        $.assignment_statement,
        $.return_statement,
        $.if_statement,
        $.comptime_if_statement,
        $.for_statement,
        $.comptime_for_statement,
        $.match_statement,
        $.let_unpack_statement,
        $.break_statement,
        $.continue_statement,
        $.with_statement,
        $.defer_statement,
        $.expression_statement
      ),

    variable_declaration: ($) =>
      seq(
        field('name', $._ident),
        choice(
          seq(':=', field('value', $._expression)),
          seq(':', field('type', $._type), '=', field('value', $._expression))
        ),
        ';'
      ),

    assignment_statement: ($) =>
      seq(
        field('target', $._expression),
        choice(
          seq(
            field('operator', choice('=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>=')),
            field('value', $._expression)
          ),
          seq(
            repeat1(seq(',', field('target', $._expression))),
            field('operator', '='),
            field('value', $._expression),
            repeat(seq(',', field('value', $._expression)))
          )
        ),
        ';'
      ),

    return_statement: ($) =>
      seq('return', optional(field('value', $._expression)), ';'),

    _if_clause: ($) =>
      choice(
        seq('let', $._unpack_pattern, '=', field('value', $._cond_expression)),
        seq(field('binding', $._ident), ':=', field('value', $._cond_expression)),
        field('condition', $._cond_expression)
      ),

    _if_clauses: ($) => seq($._if_clause, repeat(seq(',', $._if_clause))),

    if_statement: ($) =>
      prec(
        1,
        seq(
          'if',
          $._if_clauses,
          field('consequence', $.block),
          optional(
            seq('else', field('alternative', choice($.if_statement, $.block)))
          )
        )
      ),

    for_statement: ($) =>
      seq(
        optional(seq(field('label', $.label), ':')),
        'for',
        choice(
          seq(
            field('variable', $._ident),
            'in',
            field('start', $._cond_expression),
            field('range_op', choice('..', '..=')),
            field('end', $._cond_expression)
          ),
          seq(
            field('variable', $._ident),
            'in',
            field('iterable', $._cond_expression)
          ),
          $._if_clauses
        ),
        field('body', $.block)
      ),

    comptime_if_statement: ($) =>
      prec(
        1,
        seq(
          'comptime',
          'if',
          $._if_clauses,
          field('consequence', $.block),
          optional(
            seq(
              'else',
              field('alternative', choice($.comptime_if_statement, $.block))
            )
          )
        )
      ),

    comptime_for_statement: ($) =>
      seq(
        optional(seq(field('label', $.label), ':')),
        'comptime',
        'for',
        choice(
          seq(
            optional(seq(field('index', $._ident), ',')),
            field('variable', $._ident),
            'in',
            field('start', $._cond_expression),
            field('range_op', choice('..', '..=')),
            field('end', $._cond_expression)
          ),
          seq(
            optional(seq(field('index', $._ident), ',')),
            field('variable', $._ident),
            'in',
            field('iterable', $._cond_expression)
          )
        ),
        field('body', $.block)
      ),

    match_statement: ($) =>
      prec(
        1,
        seq(
          'match',
          field('scrutinee', $._cond_expression),
          '{',
          repeat($._match_arm_item),
          '}'
        )
      ),

    _match_arm_item: ($) =>
      choice(
        $.match_arm,
        $.comptime_for_match_arm,
        $.comptime_if_match_arm
      ),

    comptime_for_match_arm: ($) =>
      seq(
        'comptime',
        'for',
        optional(seq(field('index', $._ident), ',')),
        field('variable', $._ident),
        'in',
        field('iterable', $._cond_expression),
        '{',
        repeat($._match_arm_item),
        '}'
      ),

    comptime_if_match_arm: ($) =>
      seq(
        'comptime',
        'if',
        $._if_clauses,
        '{',
        repeat($._match_arm_item),
        '}',
        optional(
          seq(
            'else',
            choice(
              $.comptime_if_match_arm,
              seq('{', repeat($._match_arm_item), '}')
            )
          )
        )
      ),

    match_arm: ($) =>
      seq(
        field('pattern', $.pattern_list),
        optional(seq('if', field('guard', $._cond_expression))),
        '->',
        field('body', $.block)
      ),

    match_expression_arm: ($) =>
      seq(
        field('pattern', $.pattern_list),
        optional(seq('if', field('guard', $._cond_expression))),
        '->',
        field('value', $._expression),
        optional(',')
      ),

    pattern_list: ($) => seq($._pattern, repeat(seq('|', $._pattern))),

    _pattern: ($) =>
      choice(
        $.wildcard_pattern,
        $.literal_pattern,
        $.comptime_variant_pattern,
        $.variant_pattern,
        $.struct_variant_pattern,
        $.type_pattern
      ),

    comptime_variant_pattern: ($) =>
      seq(
        '@variant',
        '(',
        field('descriptor', $._ident),
        ')',
        optional(seq('(', field('binding', $._ident), ')'))
      ),

    wildcard_pattern: (_) => '_',

    _pattern_bound: ($) => choice(seq(optional('-'), $.integer_literal), $.byte_literal, $.char_literal),

    literal_pattern: ($) =>
      choice($.boolean_literal, $.string_literal, $.raw_string_literal, prec.right(seq($._pattern_bound, optional(seq(choice('..', '..='), $._pattern_bound))))),

    _variant_path: ($) =>
      seq(
        field('path', $.name_path),
        optional(seq($.type_arguments, '.', field('variant', $._ident)))
      ),

    struct_variant_pattern: ($) =>
      seq(
        field('path', $.name_path),
        optional($.type_arguments),
        '.',
        field('variant', $._ident),
        '{',
        optional(choice('..', seq(
          $.pattern_field,
          repeat(seq(',', $.pattern_field)),
          optional(seq(',', optional('..')))
        ))),
        '}'
      ),

    pattern_field: ($) =>
      seq(field('name', $._ident), optional(seq('=', field('binding', choice($._ident, '_'))))),

    variant_pattern: ($) =>
      prec(
        1,
        seq(
          $._variant_path,
          optional(seq('(', field('binding', choice($._ident, '_')), ')'))
        )
      ),

    type_pattern: ($) =>
      seq(field('type', $._type), '(', field('binding', $._ident), ')'),

    _unpack_pattern: ($) =>
      choice(
        seq(
          '(',
          field('binding', choice($._ident, '_')),
          ',',
          optional(
            seq(
              field('binding', choice($._ident, '_')),
              repeat(seq(',', field('binding', choice($._ident, '_')))),
              optional(',')
            )
          ),
          ')'
        ),
        seq(field('type', $._ident), '{', commaSep($.unpack_field), '}')
      ),

    let_unpack_statement: ($) =>
      seq(
        'let',
        $._unpack_pattern,
        '=',
        field('owner', $._expression),
        ';'
      ),

    unpack_field: ($) =>
      choice(
        '_',
        seq(
          field('name', $._ident),
          optional(seq(':', field('binding', choice($._ident, '_'))))
        )
      ),

    break_statement: ($) =>
      seq('break', optional(field('label', $.label)), ';'),

    continue_statement: ($) =>
      seq('continue', optional(field('label', $.label)), ';'),

    with_statement: ($) =>
      seq(
        'with',
        choice(
          seq('heap', field('body', $.block)),
          seq(
            'arena',
            field('name', $._ident),
            optional(
              seq(
                '(',
                field('chunk_size', $._expression),
                optional(seq(',', field('limit', $._expression))),
                ')'
              )
            ),
            field('body', $.block)
          )
        )
      ),

    defer_statement: ($) =>
      seq('defer', choice(field('body', $.block), seq(field('expr', $._expression), ';'))),

    expression_statement: ($) => seq($._expression, ';'),

    // -----------------------------------------------------------------------
    // Expressions (full, allowing struct literals)
    // -----------------------------------------------------------------------

    _expression: ($) =>
      choice(
        $.or_expression,
        $.binary_expression,
        $.is_expression,
        $.comptime_expression,
        $.unary_expression,
        $.borrow_expression,
        $.try_expression,
        $.must_expression,
        $.splice_expression,
        $.call_expression,
        $.member_expression,
        $.index_expression,
        $.slice_expression,
        $._primary_expression
      ),

    or_expression: ($) =>
      prec.right(
        PREC.OR_FALLBACK,
        seq(
          field('expr', $._expression),
          'or',
          choice(
            seq(
              optional(seq('(', field('binding', $._ident), ')')),
              field('body', $.block)
            ),
            field('fallback', $._expression)
          )
        )
      ),

    _is_pattern: ($) =>
      choice(
        seq('(', $.pattern_list, ')'),
        seq($._simple_pattern, repeat(seq('|', $._simple_pattern)))
      ),

    _simple_pattern: ($) =>
      choice($.variant_pattern, $.literal_pattern, $.wildcard_pattern, $.comptime_variant_pattern),

    is_expression: ($) =>
      prec.right(PREC.COMPARE, seq(field('value', $._expression), 'is', $._is_pattern)),

    _is_expression_no_struct: ($) =>
      prec.right(PREC.COMPARE, seq(field('value', $._cond_expression), 'is', $._is_pattern)),

    binary_expression: ($) =>
      choice(
        ...[
          ['||', PREC.LOGIC_OR],
          ['&&', PREC.LOGIC_AND],
          ['==', PREC.COMPARE],
          ['!=', PREC.COMPARE],
          ['<', PREC.COMPARE],
          ['<=', PREC.COMPARE],
          ['>', PREC.COMPARE],
          ['>=', PREC.COMPARE],
          ['|', PREC.BIT_OR],
          ['^', PREC.BIT_XOR],
          ['&', PREC.BIT_AND],
          ['<<', PREC.SHIFT],
          ['>>', PREC.SHIFT],
          ['+', PREC.ADD],
          ['-', PREC.ADD],
          ['*', PREC.MUL],
          ['/', PREC.MUL],
          ['%', PREC.MUL],
        ].map(([op, p]) =>
          prec.left(
            p,
            seq(
              field('left', $._expression),
              field('operator', op),
              field('right', $._expression)
            )
          )
        )
      ),

    comptime_expression: ($) =>
      prec(
        PREC.UNARY,
        seq('comptime', field('expr', $._expression))
      ),

    unary_expression: ($) =>
      prec(
        PREC.UNARY,
        seq(
          field('operator', choice('!', '*', '-', '~')),
          field('operand', $._expression)
        )
      ),

    borrow_expression: ($) =>
      prec(
        PREC.UNARY,
        seq(
          field('kind', choice('&!', '&')),
          field('operand', $._expression)
        )
      ),

    try_expression: ($) =>
      prec.left(PREC.POSTFIX, seq(field('expr', $._expression), '?')),

    must_expression: ($) =>
      prec.left(PREC.POSTFIX, seq(field('expr', $._expression), '!')),

    member_expression: ($) =>
      prec.left(
        PREC.POSTFIX,
        seq(
          field('object', $._expression),
          '.',
          field('field', choice($._ident_or_quoted, $.integer_literal))
        )
      ),

    call_expression: ($) =>
      callExpression($, $._expression, $.member_expression, $.index_expression),

    splice_expression: ($) =>
      seq('@splice', '(', $._expression, repeat(seq(',', $.splice_binding)), ')'),

    splice_binding: ($) =>
      seq(field('binding', $._expression), '->', field('target', $._ident)),

    argument_list: ($) => seq('(', commaSep($._expression), ')'),

    call_scope: ($) =>
      prec(PREC.CALL, seq('<', field('name', $._ident), '>')),

    trailing_closure: ($) =>
      prec(
        PREC.CALL,
        seq(
          field('parameters', $.closure_parameters),
          choice(
            seq('->', field('return_type', $._type), field('body', $.block)),
            field('body', $.block)
          )
        )
      ),

    index_expression: ($) =>
      prec.left(
        PREC.POSTFIX,
        seq(
          field('target', $._expression),
          '[',
          field('index', $._expression),
          ']'
        )
      ),

    slice_expression: ($) =>
      prec.left(
        PREC.POSTFIX,
        seq(
          field('target', $._expression),
          '[',
          optional(field('start', $._expression)),
          '..',
          optional(field('end', $._expression)),
          ']'
        )
      ),

    tensor_expression: ($) =>
      seq(
        'tensor',
        choice(
          'reduce',
          seq(optional(field('destination', $._ident)), '[', $._ident,
              optional(seq(',', $._ident)), ']', optional($.call_scope))
        ),
        '{', $._tensor_term, '}',
        optional(seq('with', commaSep1($.tensor_hint)))
      ),

    tensor_fusion: ($) =>
      seq('tensor', 'fuse', optional($.call_scope), '{',
          repeat1(seq(field('binding', $._ident), ':=', $.tensor_expression, ';')),
          'yield', $.tensor_expression, ';', '}'),

    tensor_hint: ($) => prec.right(seq(field('name', $._ident), $.argument_list, optional($.call_scope))),

    _tensor_term: ($) =>
      choice(
        $._ident,
        $.float_literal,
        $.tensor_access,
        $.tensor_operation,
        $.tensor_binary,
        seq('(', $._tensor_term, ')'),
        prec(PREC.UNARY, seq('-', $._tensor_term))
      ),

    tensor_access: ($) =>
      seq(field('value', $._ident), '[', $._ident, optional(seq(',', $._ident)), ']'),

    tensor_operation: ($) =>
      seq(field('name', $._ident), '(', commaSep1($._tensor_term), ')',
          optional(seq('{', commaSep1($._tensor_term), '}'))),

    tensor_binary: ($) =>
      choice(
        prec.left(PREC.ADD, seq($._tensor_term, choice('+', '-'), $._tensor_term)),
        prec.left(PREC.MUL, seq($._tensor_term, choice('*', '/'), $._tensor_term))
      ),

    _primary_expression: ($) =>
      choice(
        $.tensor_expression,
        $.tensor_fusion,
        $.integer_literal,
        $.float_literal,
        $.string_literal,
        $.byte_string_literal,
        $.raw_string_literal,
        $.byte_literal,
        $.char_literal,
        $.boolean_literal,
        $.none_literal,
        $.cast_expression,
        $.proven_expression,
        $.intrinsic_identifier,
        $.lexeme_literal,
        $.array_literal,
        $.array_repeat_literal,
        $.struct_expression,
        $.closure_expression,
        $.if_expression,
        $.comptime_if_expression,
        $.match_expression,
        $.tuple_literal,
        $.parenthesized_expression,
        $.absolute_identifier,
        $._ident_or_quoted
      ),

    cast_expression: ($) =>
      seq(
        '@cast',
        '(',
        field('type', $._type),
        ',',
        field('value', $._expression),
        ')',
        optional(field('scope', $.call_scope))
      ),

    proven_expression: ($) =>
      prec(
        1,
        seq(
          'proven',
          '(',
          field('lhs', $._ident),
          field('relation', choice('==', 'outlives')),
          field('rhs', $._ident),
          ')'
        )
      ),

    array_literal: ($) => seq('[', commaSep($._expression), ']'),

    array_repeat_literal: ($) =>
      seq(
        '[',
        field('value', $._expression),
        ';',
        field('count', $._expression),
        ']'
      ),

    struct_expression: ($) =>
      seq(
        field('name', $.name_path),
        optional(seq(field('type_arguments', $.type_arguments), optional(seq('.', field('variant', $._ident))))),
        field('fields', $.field_initializer_list)
      ),

    field_initializer_list: ($) =>
      seq('{', commaSep($._field_initializer_item), '}'),

    _field_initializer_item: ($) =>
      choice(
        $.field_initializer,
        $.comptime_for_field_initializer,
        $.comptime_if_field_initializer
      ),

    comptime_field_initializer: ($) =>
      seq(
        '@field',
        '(',
        field('descriptor', $._ident),
        ')',
        '=',
        field('value', $._expression),
        ';'
      ),

    _comptime_field_stmt: ($) =>
      choice(
        $.comptime_field_initializer,
        seq($.field_initializer, ';'),
        $.comptime_for_field_initializer,
        $.comptime_if_field_initializer
      ),

    comptime_for_field_initializer: ($) =>
      seq(
        'comptime',
        'for',
        optional(seq(field('index', $._ident), ',')),
        field('variable', $._ident),
        'in',
        field('iterable', $._cond_expression),
        '{',
        repeat($._comptime_field_stmt),
        '}'
      ),

    comptime_if_field_initializer: ($) =>
      seq(
        'comptime',
        'if',
        $._if_clauses,
        '{',
        repeat($._comptime_field_stmt),
        '}',
        optional(
          seq(
            'else',
            choice(
              $.comptime_if_field_initializer,
              seq('{', repeat($._comptime_field_stmt), '}')
            )
          )
        )
      ),

    field_initializer: ($) =>
      seq(field('name', $._ident), optional(seq('=', field('value', $._expression)))),

    closure_expression: ($) =>
      prec.right(
        seq(
          field('parameters', $.closure_parameters),
          choice(
            seq('->', field('return_type', $._type), field('body', $.block)),
            field('body', $.block),
            field('body', $._expression)
          )
        )
      ),

    closure_parameters: ($) =>
      choice(
        '||',
        seq(
          '|',
          optional(field('storage_parameters', $.storage_parameters)),
          commaSep($.closure_parameter),
          '|'
        )
      ),

    closure_parameter: ($) =>
      seq(
        field('name', $._ident),
        optional(
          seq(
            ':',
            field('type', $._base_type),
            optional(field('storage_tag', $.storage_tag)),
            optional(seq('!', field('error_type', $._base_type)))
          )
        )
      ),

    if_expression: ($) =>
      seq(
        'if',
        $._if_clauses,
        '{',
        field('consequence', $._expression),
        '}',
        'else',
        field(
          'alternative',
          choice($.if_expression, seq('{', $._expression, '}'))
        )
      ),

    comptime_if_expression: ($) =>
      prec.dynamic(1, seq(
        'comptime',
        'if',
        $._if_clauses,
        '{',
        field('consequence', $._expression),
        '}',
        'else',
        field(
          'alternative',
          choice($.comptime_if_expression, seq('{', $._expression, '}'))
        )
      )),

    match_expression: ($) =>
      seq(
        'match',
        field('scrutinee', $._cond_expression),
        '{',
        repeat($.match_expression_arm),
        '}'
      ),

    parenthesized_expression: ($) => seq('(', $._expression, ')'),

    tuple_literal: ($) =>
      seq('(', $._expression, ',', optional(commaSep1($._expression)), ')'),

    absolute_identifier: ($) => seq('.', $._ident_or_quoted),

    // -----------------------------------------------------------------------
    // Condition expressions (struct literals disallowed at top level)
    // -----------------------------------------------------------------------

    _cond_expression: ($) =>
      choice(
        alias($._or_expression_no_struct, $.or_expression),
        alias($._binary_expression_no_struct, $.binary_expression),
        alias($._is_expression_no_struct, $.is_expression),
        alias($._comptime_expression_no_struct, $.comptime_expression),
        alias($._unary_expression_no_struct, $.unary_expression),
        alias($._borrow_expression_no_struct, $.borrow_expression),
        alias($._try_expression_no_struct, $.try_expression),
        alias($._must_expression_no_struct, $.must_expression),
        $.splice_expression,
        alias($._call_expression_no_struct, $.call_expression),
        alias($._member_expression_no_struct, $.member_expression),
        alias($._index_expression_no_struct, $.index_expression),
        alias($._slice_expression_no_struct, $.slice_expression),
        $._primary_expression_no_struct
      ),

    _or_expression_no_struct: ($) =>
      prec.right(
        PREC.OR_FALLBACK,
        seq(
          field('expr', $._cond_expression),
          'or',
          choice(
            seq(
              optional(seq('(', field('binding', $._ident), ')')),
              field('body', $.block)
            ),
            field('fallback', $._cond_expression)
          )
        )
      ),

    _binary_expression_no_struct: ($) =>
      choice(
        ...[
          ['||', PREC.LOGIC_OR],
          ['&&', PREC.LOGIC_AND],
          ['==', PREC.COMPARE],
          ['!=', PREC.COMPARE],
          ['<', PREC.COMPARE],
          ['<=', PREC.COMPARE],
          ['>', PREC.COMPARE],
          ['>=', PREC.COMPARE],
          ['|', PREC.BIT_OR],
          ['^', PREC.BIT_XOR],
          ['&', PREC.BIT_AND],
          ['<<', PREC.SHIFT],
          ['>>', PREC.SHIFT],
          ['+', PREC.ADD],
          ['-', PREC.ADD],
          ['*', PREC.MUL],
          ['/', PREC.MUL],
          ['%', PREC.MUL],
        ].map(([op, p]) =>
          prec.left(
            p,
            seq(
              field('left', $._cond_expression),
              field('operator', op),
              field('right', $._cond_expression)
            )
          )
        )
      ),

    _comptime_expression_no_struct: ($) =>
      prec(
        PREC.UNARY,
        seq('comptime', field('expr', $._cond_expression))
      ),

    _unary_expression_no_struct: ($) =>
      prec(
        PREC.UNARY,
        seq(
          field('operator', choice('!', '*', '-', '~')),
          field('operand', $._cond_expression)
        )
      ),

    _borrow_expression_no_struct: ($) =>
      prec(
        PREC.UNARY,
        seq(
          field('kind', choice('&!', '&')),
          field('operand', $._cond_expression)
        )
      ),

    _try_expression_no_struct: ($) =>
      prec.left(PREC.POSTFIX, seq(field('expr', $._cond_expression), '?')),

    _must_expression_no_struct: ($) =>
      prec.left(PREC.POSTFIX, seq(field('expr', $._cond_expression), '!')),

    _member_expression_no_struct: ($) =>
      prec.left(
        PREC.POSTFIX,
        seq(
          field('object', $._cond_expression),
          '.',
          field('field', choice($._ident_or_quoted, $.integer_literal))
        )
      ),

    _call_expression_no_struct: ($) =>
      callExpression(
        $,
        $._cond_expression,
        alias($._member_expression_no_struct, $.member_expression),
        alias($._index_expression_no_struct, $.index_expression)
      ),

    _index_expression_no_struct: ($) =>
      prec.left(
        PREC.POSTFIX,
        seq(
          field('target', $._cond_expression),
          '[',
          field('index', $._expression),
          ']'
        )
      ),

    _slice_expression_no_struct: ($) =>
      prec.left(
        PREC.POSTFIX,
        seq(
          field('target', $._cond_expression),
          '[',
          optional(field('start', $._expression)),
          '..',
          optional(field('end', $._expression)),
          ']'
        )
      ),

    _closure_expression_no_struct: ($) =>
      prec.right(
        seq(
          field('parameters', $.closure_parameters),
          choice(
            seq('->', field('return_type', $._type), field('body', $.block)),
            field('body', $.block),
            field('body', $._cond_expression)
          )
        )
      ),

    _parenthesized_expression_no_struct: ($) => seq('(', $._expression, ')'),

    _primary_expression_no_struct: ($) =>
      choice(
        $.tensor_expression,
        $.tensor_fusion,
        $.integer_literal,
        $.float_literal,
        $.string_literal,
        $.byte_string_literal,
        $.raw_string_literal,
        $.byte_literal,
        $.char_literal,
        $.boolean_literal,
        $.none_literal,
        $.cast_expression,
        $.proven_expression,
        $.intrinsic_identifier,
        $.lexeme_literal,
        $.array_literal,
        $.array_repeat_literal,
        alias($._closure_expression_no_struct, $.closure_expression),
        $.if_expression,
        $.comptime_if_expression,
        $.match_expression,
        $.tuple_literal,
        alias($._parenthesized_expression_no_struct, $.parenthesized_expression),
        $.absolute_identifier,
        $._ident_or_quoted
      ),

    // -----------------------------------------------------------------------
    // Lexical tokens
    // -----------------------------------------------------------------------

    _ident: ($) =>
      choice(
        $.identifier,
        ...CONTEXTUAL_KEYWORDS.map((kw) => alias(kw, $.identifier))
      ),

    _ident_or_quoted: ($) => choice($._ident, $.quoted_identifier),

    identifier: (_) => /[A-Za-z_][A-Za-z0-9_]*/,

    quoted_identifier: (_) => /`[^`\n]+`/,

    intrinsic_identifier: (_) => /@[A-Za-z_][A-Za-z0-9_]*/,

    label: (_) => /'[A-Za-z_][A-Za-z0-9_]*/,

    integer_literal: (_) => token(choice(/0x[0-9a-fA-F](_?[0-9a-fA-F])*/, /0b[01](_?[01])*/, /[0-9](_?[0-9])*/)),

    float_literal: (_) => token(/[0-9]+\.[0-9]+([eE][+-]?[0-9]+)?/),

    boolean_literal: (_) => choice('true', 'false'),

    none_literal: (_) => 'none',

    string_literal: ($) =>
      seq(
        '"',
        repeat(choice($.escape_sequence, token.immediate(/[^"\\\n\r]+/))),
        '"'
      ),

    escape_sequence: (_) => token.immediate(/\\([nrt\\"0']|u\{[0-9a-fA-F]{1,6}\})/),

    byte_literal: (_) =>
      token(seq("b'", choice(/\\[nrt\\'0]/, /\\x[0-9a-fA-F]{2}/, /[^'\\\n\r]/), "'")),

    byte_string_literal: (_) => token(seq('b"', repeat(choice(/\\[nrt\\"0]/, /\\x[0-9a-fA-F]{2}/, /[ !#-\[\]-~]/)), '"')),

    // Longer than the label that shares its prefix, so `'a'` is never a label.
    char_literal: (_) =>
      token(seq("'", choice(/\\[nrt\\'0]/, /\\u\{[0-9a-fA-F]{1,6}\}/, /[^'\\\n\r]/), "'")),

    line_comment: (_) => token(seq('//', /[^\n]*/)),
  },
});
