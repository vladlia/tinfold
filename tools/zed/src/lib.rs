use zed_extension_api::{self as zed, settings::LspSettings, LanguageServerId, Result, Worktree};

const SERVER_NAME: &str = "tinfold";
const BINARY_NAME: &str = "tinfold-lsp";

struct TinfoldExtension;

impl TinfoldExtension {
    fn resolve_binary(
        &self,
        worktree: &Worktree,
    ) -> Result<(String, Vec<String>, Vec<(String, String)>)> {
        let lsp_settings = LspSettings::for_worktree(SERVER_NAME, worktree).ok();
        let binary_settings = lsp_settings.as_ref().and_then(|s| s.binary.as_ref());

        let args = binary_settings
            .and_then(|b| b.arguments.clone())
            .unwrap_or_default();

        let env = binary_settings
            .and_then(|b| b.env.clone())
            .map(|m| m.into_iter().collect())
            .unwrap_or_else(|| worktree.shell_env());

        // 1. Explicit Zed setting: `lsp.tinfold.binary.path`
        if let Some(path) = binary_settings.and_then(|b| b.path.clone()) {
            return Ok((path, args, env));
        }

        // 2. `$PATH` lookup via `worktree.which("tinfold-lsp")`
        if let Some(path) = worktree.which(BINARY_NAME) {
            return Ok((path, args, env));
        }

        Err(
            "tinfold-lsp binary not found on PATH; install tinfold-lsp on PATH or set lsp.tinfold.binary.path in Zed settings"
                .to_string(),
        )
    }
}

impl zed::Extension for TinfoldExtension {
    fn new() -> Self {
        Self
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &Worktree,
    ) -> Result<zed::Command> {
        let (command, args, env) = self.resolve_binary(worktree)?;
        Ok(zed::Command { command, args, env })
    }
}

zed::register_extension!(TinfoldExtension);
