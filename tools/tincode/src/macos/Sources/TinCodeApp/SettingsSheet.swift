import SwiftUI
import TinCodeCore
import TinCodeKit

/// Minimalist settings sheet opened via ⌘,.
struct SettingsSheet: View {
    @Bindable var model: WindowModel

    var body: some View {
        @Bindable var settings = model.settings
        VStack(alignment: .leading, spacing: 18) {
            HStack {
                Text("Settings").font(Ink.heading(20))
                Spacer()
                Keycap(keys: AppCommand.settings.keys)
            }

            VStack(alignment: .leading, spacing: 10) {
                Text("Appearance").font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                Picker("Theme", selection: $settings.theme) {
                    ForEach(Settings.Theme.allCases, id: \.self) { theme in
                        Text(theme.rawValue.capitalized).tag(theme)
                    }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
            }

            Divider().overlay(Ink.border)

            VStack(alignment: .leading, spacing: 10) {
                Text("Editing").font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                toggleRow("Vim Mode", command: .vim, isOn: $settings.vim)
                Toggle("Auto-Save", isOn: $settings.autoSaves)
                Toggle("Format on Save", isOn: $settings.formatsOnSave)
            }

            Divider().overlay(Ink.border)

            VStack(alignment: .leading, spacing: 10) {
                Text("Interface").font(.system(size: 12, weight: .semibold)).foregroundStyle(Ink.secondary)
                Toggle("Show Hot Keys", isOn: $settings.showHotKeys)
                toggleRow("Show Keystrokes", command: .keystrokes, isOn: $settings.showKeystrokes)
            }

            HStack {
                Spacer()
                Button { model.sheet = nil } label: {
                    HStack(spacing: 6) {
                        Text("Done")
                        Keycap(keys: "Esc")
                    }
                }
                .keyboardShortcut(.cancelAction)
            }
        }
        .padding(22)
        .frame(width: 400)
        .background(Ink.surface)
    }

    private func toggleRow(_ title: String, command: AppCommand, isOn: Binding<Bool>) -> some View {
        HStack {
            Toggle(title, isOn: isOn)
            Spacer()
            Keycap(keys: command.keys)
        }
    }
}
