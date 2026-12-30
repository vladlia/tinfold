import {StreamLanguage} from "@codemirror/language"
import {cpp} from "@codemirror/lang-cpp"
import {css} from "@codemirror/lang-css"
import {go} from "@codemirror/lang-go"
import {html} from "@codemirror/lang-html"
import {javascript} from "@codemirror/lang-javascript"
import {json} from "@codemirror/lang-json"
import {markdown} from "@codemirror/lang-markdown"
import {python} from "@codemirror/lang-python"
import {rust} from "@codemirror/lang-rust"
import {yaml} from "@codemirror/lang-yaml"
import {dockerFile} from "@codemirror/legacy-modes/mode/dockerfile"
import {ruby} from "@codemirror/legacy-modes/mode/ruby"
import {shell} from "@codemirror/legacy-modes/mode/shell"
import {swift} from "@codemirror/legacy-modes/mode/swift"
import {toml} from "@codemirror/legacy-modes/mode/toml"

const legacy = mode => () => StreamLanguage.define(mode)

// The highlighting for each language ID of the protocol for language servers. Others get plain text.
export const languages = {
  c: cpp, cpp, css, go, html, json, markdown, python, rust, yaml,
  javascript: () => javascript({jsx: true}), javascriptreact: () => javascript({jsx: true}),
  typescript: () => javascript({typescript: true}),
  typescriptreact: () => javascript({jsx: true, typescript: true}),
  dockerfile: legacy(dockerFile), ruby: legacy(ruby), shellscript: legacy(shell), swift: legacy(swift),
  toml: legacy(toml)
}
