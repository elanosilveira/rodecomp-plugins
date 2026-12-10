//! The command line: the same commands, output and exit codes as the former scripts/plugins.py.

use std::collections::BTreeSet;
use std::io::Write;
use std::path::{Path, PathBuf};

use clap::{Parser, Subcommand, ValueEnum};
use ro_plugins_core::manifest::{self, is_disabled};
use ro_plugins_core::ops::{Client, EXIT_OK, EXIT_USAGE, Outcome, Refused, parenthesised};
use ro_plugins_core::resolve;
use ro_plugins_core::status::{Processes, freshness};
use ro_plugins_core::translation::{self, Installed, Mode, Progress, Repository, Version};

use crate::{elevate, paths};

#[derive(Parser)]
#[command(
    name = "ro-plugins",
    version,
    about = "Plugin manager for a rodecomp client directory: what is installed, what the host loaded or not and why, \
             and switches. Without a command it opens the GUI.",
    after_help = "Exit codes: 0 success, 1 refused or failed (dependency problem, unknown plugin), 2 usage error, \
                  3 refused because the game is running from this client directory."
)]
pub struct Args {
    /// Client directory [default: C:/Games/Ragnarok]
    #[arg(long, global = true, value_name = "DIR", conflicts_with = "exe")]
    pub client: Option<PathBuf>,
    /// Game executable; the client directory is its folder
    #[arg(long, global = true, value_name = "FILE")]
    pub exe: Option<PathBuf>,
    /// Build output: <repo>/build or its plugins/ directory [default: <repo>/build]
    #[arg(long, global = true, value_name = "DIR")]
    pub build: Option<PathBuf>,
    #[command(subcommand)]
    pub command: Option<Command>,
}

#[derive(Subcommand)]
pub enum Command {
    /// Open the window (also the default without a command)
    Gui,
    /// Installed plugins with recorded and predicted state
    List,
    /// Manifest, dependents, state and reason
    Info { name: String },
    /// Turn a plugin off (adds it to plugins/disabled.txt; warns about dependents)
    Disable { name: String },
    /// Turn a plugin and its needed dependencies on
    Enable { name: String },
    /// Copy plugins (and missing dependencies) from the build output
    Install {
        /// Default: every built plugin
        #[arg(value_name = "NAME")]
        names: Vec<String>,
        /// Install despite unsatisfied dependencies
        #[arg(long)]
        force: bool,
    },
    /// Set a plugin setting in plugins/<NAME>.toml; VALUE is TOML: true, 3, 0.5, '"text"', '["a.grf", "b.grf"]'
    Set { name: String, key: String, value: String },
    /// Reset a plugin setting to its default (removes its value)
    Reset { name: String, key: String },
    /// Write which plugins are on and every changed setting to FILE (a TOML file to back up or share)
    Export { file: std::path::PathBuf },
    /// Apply a file from `export`: listed plugins turn on/off, listed settings change; the rest stays as it is
    Import { file: std::path::PathBuf },
    /// Remove a plugin's .dll, .pdb and .toml
    Uninstall {
        name: String,
        /// Also uninstall the plugins that depend on it
        #[arg(long)]
        force: bool,
    },
    /// Make a game exe without the plugin loader load plugins: it becomes <stem>.original.exe, the plugin exe of the
    /// build output takes its name, and the host and every plugin are installed (new ones off except AllowModifiedGrfs,
    /// ClientInfo, FastObsoleteCheck, FixMinimapWindowFps, FixShortcutWindowFps, FixSkillWindowFps, Fonts, GrfsEmbedded,
    /// ProcessPriority, ReadDataFolderFirst, ServiceFixes, SleepDelays, SystemTweaks, UiTweaks, WindowFrame and WindowIcon, with their
    /// recommended settings). Asks for administrator rights only when the folder is not writable
    Setup,
    /// Replace the plugin exe, host and every plugin from the build output; settings, disabled.txt and the backup stay
    Update,
    /// Put <stem>.original.exe back as the game exe (the plugin files stay, unused)
    Restore,
    /// A fan translation from GitHub (by default llchrisll's ROenglishRE, Renewal): install or update downloads it into
    /// data\ and SystemEN\ and turns on ReadDataFolderFirst, CustomPaths and LuaOverrides; remove deletes its files and
    /// restores yours (plugin settings stay); versions lists the commits to choose from
    Translation {
        #[arg(value_enum)]
        action: TranslationAction,
        /// Another translation in ROenglishRE's layout: a GitHub git URL (https://github.com/owner/name.git) or a local
        /// folder (installed as it is, no versions). Kept: a later update uses it. Default: the installed one, else
        /// https://github.com/llchrisll/ROenglishRE.git
        #[arg(long)]
        repo: Option<String>,
        /// The version for install/update: recommended (ROenglishRE's, tested with this client), latest, or a
        /// commit sha from `translation versions`. Kept: a later update follows it. Default: the installed one, else
        /// recommended (latest for another repository)
        #[arg(long)]
        version: Option<String>,
    },
    /// Internal: setup/update/restore in the elevated copy started by setup/update/restore
    #[command(hide = true)]
    Elevated {
        #[arg(value_enum)]
        op: elevate::Op,
        /// Account (SID) given modify rights on <client>/plugins
        #[arg(long)]
        grant: Option<String>,
        /// Where the exit code and report go
        #[arg(long)]
        result: PathBuf,
    },
}

#[derive(Clone, Copy, ValueEnum)]
pub enum TranslationAction {
    Install,
    Update,
    Remove,
    Status,
    Versions,
}

/// Paths as plugins.py printed them (pathlib uses backslashes on Windows).
fn native(path: PathBuf) -> PathBuf {
    if cfg!(windows) { PathBuf::from(path.to_string_lossy().replace('/', "\\")) } else { path }
}

pub fn run(args: Args, command: Command) -> i32 {
    let client_dir = match &args.exe {
        Some(exe) => {
            if !exe.is_file() {
                eprintln!("ro-plugins: error: --exe {}: not a file", native(exe.clone()).display());
                return EXIT_USAGE;
            }
            let exe = std::path::absolute(exe).unwrap_or_else(|_| exe.clone());
            native(exe.parent().map(Path::to_owned).unwrap_or_default())
        }
        None => native(args.client.unwrap_or_else(|| PathBuf::from(paths::DEFAULT_CLIENT))),
    };
    if !client_dir.is_dir() {
        eprintln!("ro-plugins: error: --client {}: not a directory", client_dir.display());
        return EXIT_USAGE;
    }
    let build = args.build.map(native).or_else(paths::default_build);
    let op = match &command {
        Command::Setup => Some(elevate::Op::Setup),
        Command::Update => Some(elevate::Op::Update),
        Command::Restore => Some(elevate::Op::Restore),
        _ => None,
    };
    if let Some(op) = op {
        let Some(exe) = args.exe.as_ref().map(|exe| std::path::absolute(exe).unwrap_or_else(|_| exe.clone())).or_else(|| paths::exe_in(&client_dir)) else {
            eprintln!("ro-plugins: error: no game exe found in {}; pass --exe FILE", client_dir.display());
            return EXIT_USAGE;
        };
        let request = elevate::Request { op, exe: native(exe), build };
        return report(elevate::perform(&request, elevate::elevated));
    }
    if let Command::Elevated { op, grant, result } = command {
        let Some(exe) = args.exe else {
            eprintln!("ro-plugins: error: elevated needs --exe");
            return EXIT_USAGE;
        };
        let request = elevate::Request { op, exe: native(std::path::absolute(&exe).unwrap_or(exe)), build };
        let reply = elevate::run_here(&request, grant.as_deref());
        if let Err(error) = elevate::write_result(&result, &reply) {
            eprintln!("ro-plugins: error: writing {}: {error}", result.display());
        }
        return reply.code;
    }
    let client = Client::new(client_dir);
    let exe = args.exe.as_ref().map(|exe| std::path::absolute(exe).unwrap_or_else(|_| exe.clone())).or_else(|| paths::exe_in(&client.dir));
    let mut out = Vec::new();
    let processes = || Processes::new();
    let outcome: Outcome = match command {
        Command::Gui | Command::Setup | Command::Update | Command::Restore | Command::Elevated { .. } => unreachable!("handled above"),
        Command::List => {
            exe_line(exe.as_deref(), &mut out);
            Ok(list(&client, &processes(), &mut out))
        }
        Command::Info { name } => info(&client, &name, &processes(), &mut out).inspect(|_| exe_line(exe.as_deref(), &mut out)),
        Command::Disable { name } => client.disable(&name, &processes(), &mut out),
        Command::Enable { name } => client.enable(&name, &processes(), &mut out),
        Command::Set { name, key, value } => match value.parse::<toml_edit::Value>() {
            Ok(value) => client.set_value(&name, &key, Some(&toml_edit::Item::Value(value)), &processes(), &mut out),
            Err(error) => {
                eprintln!(
                    "ro-plugins: error: VALUE {value:?} is not a TOML value ({}); quote strings, e.g. '\"text\"'",
                    error.message().trim_end()
                );
                return EXIT_USAGE;
            }
        },
        Command::Reset { name, key } => client.set_value(&name, &key, None, &processes(), &mut out),
        Command::Export { file } => ro_plugins_core::profile::export_to(&client, &file).map(|()| {
            out.push(format!("settings written to {}", file.display()));
            ro_plugins_core::ops::EXIT_OK
        }),
        Command::Import { file } => ro_plugins_core::profile::plan_import_from(&client, &file).and_then(|plan| {
            for skipped in &plan.skipped {
                out.push(format!("skipped: {skipped}"));
            }
            for change in plan.changes.iter().filter(|change| change.missing_path) {
                out.push(format!("warning: {} {} = {} does not exist on this PC", change.plugin, change.key, change.to));
            }
            ro_plugins_core::profile::apply_import(&client, &plan, &processes(), &mut out)
        }),
        Command::Uninstall { name, force } => client.uninstall(&name, force, &processes(), &mut out),
        Command::Install { names, force } => match build {
            Some(build) => client.install(&paths::build_plugins(&build), &names, force, &processes(), &mut out),
            None => {
                eprintln!("ro-plugins: error: no build output found; pass --build DIR");
                return EXIT_USAGE;
            }
        },
        Command::Translation { action, repo, version } => {
            translation_command(&client, action, repo.as_deref(), version.as_deref(), &processes(), &mut out)
        }
    };
    for line in &out {
        println!("{line}");
    }
    match outcome {
        Ok(code) => code,
        Err(refused) => {
            eprintln!("{refused}");
            refused.code
        }
    }
}

/// `exe Ragexe.exe: plugin build (loads plugins)`, and the backup when there is one.
fn exe_line(exe: Option<&Path>, out: &mut Vec<String>) {
    let Some(exe) = exe else { return out.push("exe: none found (pass --exe FILE)".to_owned()) };
    let name = exe.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    out.push(format!("exe {name}: {}", ro_plugins_core::exe::exe_kind(exe).describe()));
    let backup = ro_plugins_core::setup::backup_of(exe);
    if backup.is_file() {
        out.push(format!("original exe kept as {}", backup.file_name().unwrap_or_default().to_string_lossy()));
    }
}

/// `translation install|update|remove|status|versions`; downloads show their progress on stderr.
fn translation_command(
    client: &Client,
    action: TranslationAction,
    repo: Option<&str>,
    version: Option<&str>,
    processes: &Processes,
    out: &mut Vec<String>,
) -> Outcome {
    let repository = repo.map(Repository::parse).transpose().map_err(Refused::new)?;
    let version = version.map(Version::parse).transpose().map_err(Refused::new)?;
    let installed = Installed::read(&client.plugins).map_err(Refused::new)?;
    // The repository `versions` and `status` look at: the one asked for, else the installed one, else the default.
    let shown = repository.clone().or_else(|| installed.as_ref().map(|installed| installed.repository.clone())).unwrap_or_default();
    let mut progress = |state: Progress| {
        let line = if state.to_extract > 0 {
            format!("extracting {}/{} files", state.extracted, state.to_extract)
        } else {
            match state.total {
                Some(total) => format!("downloading {:.1}/{:.1} MB", mb(state.downloaded), mb(total)),
                None => format!("downloading {:.1} MB", mb(state.downloaded)),
            }
        };
        let mut stderr = std::io::stderr();
        let _ = write!(stderr, "\r{line:<40}");
        let _ = stderr.flush();
    };
    let outcome = match action {
        TranslationAction::Install => translation::sync(client, Mode::Install, repository, version, processes, &mut progress, out),
        TranslationAction::Update => translation::sync(client, Mode::Update, repository, version, processes, &mut progress, out),
        TranslationAction::Remove => translation::remove(client, processes, out),
        TranslationAction::Versions => {
            let commits = translation::recent_commits(&shown, 30).map_err(Refused::new)?;
            out.push(format!("{}:", shown.url()));
            let installed = installed.filter(|installed| installed.repository == shown).map(|installed| installed.commit);
            for (index, commit) in commits.iter().enumerate() {
                let mut tags = Vec::new();
                if index == 0 {
                    tags.push("latest");
                }
                if shown.is_default() && commit.sha == translation::RECOMMENDED {
                    tags.push("recommended");
                }
                if installed.as_deref() == Some(commit.sha.as_str()) {
                    tags.push("installed");
                }
                let tags = if tags.is_empty() { String::new() } else { format!("  [{}]", tags.join(", ")) };
                out.push(format!("{}  {}  {}{tags}", &commit.sha[..7], commit.date, commit.title));
            }
            Ok(EXIT_OK)
        }
        TranslationAction::Status => {
            match installed {
                None => out.push("translation: not installed".to_owned()),
                Some(installed) => {
                    out.push(format!(
                        "translation: {} commit {} (version {}, compatibility {}), installed {}, {} files, {} of your files backed up",
                        installed.repository.slug(),
                        installed.commit,
                        installed.version.as_setting(),
                        installed.compatibility,
                        installed.installed,
                        installed.files.len(),
                        installed.backups.len()
                    ));
                    match translation::commit_for(&installed.repository, &installed.version) {
                        Ok(wanted) if wanted == installed.commit => out.push("up to date".to_owned()),
                        Ok(wanted) => out.push(format!("update available: commit {wanted}")),
                        Err(why) => out.push(format!("could not check for updates: {why}")),
                    }
                }
            }
            Ok(EXIT_OK)
        }
    };
    if matches!(action, TranslationAction::Install | TranslationAction::Update) {
        eprintln!();
    }
    outcome
}

fn mb(bytes: u64) -> f64 {
    bytes as f64 / (1024.0 * 1024.0)
}

/// Prints an elevated or local setup/update/restore reply.
fn report(reply: elevate::Reply) -> i32 {
    for line in &reply.out {
        println!("{line}");
    }
    if let Some(error) = &reply.error {
        eprintln!("{error}");
    }
    reply.code
}

/// Columns left-aligned to the widest cell, trailing spaces removed.
fn table(rows: &[Vec<String>], out: &mut Vec<String>) {
    let columns = rows[0].len();
    let widths: Vec<usize> =
        (0..columns).map(|i| rows.iter().map(|row| row[i].chars().count()).max().unwrap_or(0)).collect();
    for row in rows {
        let line: Vec<String> = row.iter().zip(&widths).map(|(cell, width)| format!("{cell:<width$}")).collect();
        out.push(line.join("  ").trim_end().to_owned());
    }
}

fn list(client: &Client, processes: &Processes, out: &mut Vec<String>) -> i32 {
    let (found, errors) = client.manifests();
    let status = client.status();
    let predicted = resolve::predict(&client.plugins);
    if !status.header.is_empty() {
        let field = |key| status.header(key).unwrap_or("None");
        out.push(format!(
            "host {}, api {}, exe {}, pid {}, started {}",
            field("host"),
            field("api"),
            status.header("exe").unwrap_or("?"),
            field("pid"),
            field("started")
        ));
    }
    for note in freshness(&client.dir, &client.plugins, &status, processes).notes {
        out.push(format!("status.txt: {note}"));
    }
    let mut rows = vec![["CATEGORY", "NAME", "VERSION", "DEPENDS", "RECORDED", "PREDICTED", "REASON"].map(String::from).to_vec()];
    let mut mismatches = 0;
    let mut names: Vec<&String> = found.keys().chain(predicted.keys()).collect::<BTreeSet<_>>().into_iter().collect();
    let category = |name: &String| found.get(name).map_or("-".to_owned(), |m| m.category.clone());
    names.sort_by_key(|name| (category(name).to_lowercase(), name.to_lowercase()));
    for name in names {
        let manifest = found.get(name);
        let depends = match manifest {
            Some(m) if !m.depends.is_empty() => {
                m.depends.iter().map(|d| format!("{} {}", d.name, d.text)).collect::<Vec<_>>().join(", ")
            }
            _ => "-".into(),
        };
        let recorded = status.plugins.get(name);
        let prediction = &predicted[name];
        let mut state = prediction.state.as_str().to_owned();
        if recorded.is_some_and(|r| r.state != state) {
            state += "  <- MISMATCH";
            mismatches += 1;
        }
        let reason = recorded.map(|r| r.reason.as_str()).filter(|r| !r.is_empty()).unwrap_or(&prediction.reason);
        rows.push(vec![
            category(name),
            name.clone(),
            manifest.map_or("-".into(), |m| m.version.to_string()),
            depends,
            recorded.map_or("-".into(), |r| r.state.clone()),
            state,
            reason.to_owned(),
        ]);
    }
    table(&rows, out);
    out.extend(errors.iter().map(|error| format!("invalid manifest: {error}")));
    if mismatches > 0 {
        out.push(format!(
            "{mismatches} recorded state(s) differ from the prediction: restart the game to apply the installed files \
             and disabled.txt, or see RoPluginHost.log for load/init failures."
        ));
    }
    EXIT_OK
}

/// `<Name>.dll/.pdb/.toml` (and a leftover `.plugin`) present in `plugins`, sorted.
pub fn plugin_files(plugins: &Path, name: &str) -> Vec<String> {
    let mut files: Vec<String> = std::fs::read_dir(plugins)
        .into_iter()
        .flatten()
        .filter_map(|entry| entry.ok())
        .map(|entry| entry.path())
        .filter(|path| {
            path.file_stem().is_some_and(|stem| stem.to_string_lossy().eq_ignore_ascii_case(name))
                && path.extension().is_some_and(|ext| matches!(ext.to_str(), Some("dll" | "pdb" | "toml" | "plugin")))
        })
        .filter_map(|path| path.file_name().map(|name| name.to_string_lossy().into_owned()))
        .collect();
    files.sort();
    files
}

fn info(client: &Client, name: &str, processes: &Processes, out: &mut Vec<String>) -> Outcome {
    let (found, _) = client.manifests();
    let name = client.canonical(&found, name)?;
    let manifest = &found[&name];
    let status = client.status();
    let recorded = status.plugins.get(&name);
    let prediction = resolve::predict(&client.plugins).remove(&name).expect("an installed plugin is predicted");
    out.push(format!("{name} {}", manifest.version));
    if !manifest.description.is_empty() {
        out.push(manifest.description.clone());
    }
    out.push(format!("manifest {}:", manifest.path.display()));
    out.extend(manifest.text().lines().map(|line| format!("    {line}")));
    if manifest.settings.is_empty() {
        out.push("settings: (none)".into());
    } else {
        out.push("settings:".into());
        for setting in &manifest.settings {
            let source = match (&setting.value, &setting.error) {
                (Some(_), _) => String::new(),
                (None, Some(why)) => format!(" (default; the value is invalid: {why})"),
                (None, None) => " (default)".to_owned(),
            };
            out.push(format!("    {} ({}) = {}{source}", setting.key, setting.kind.name(), setting.current()));
        }
    }
    out.push(format!("files: {}", plugin_files(&client.plugins, &name).join(", ")));
    let users = resolve::dependents(&found, &name);
    out.push(format!("dependents: {}", if users.is_empty() { "(none)".into() } else { users.join(", ") }));
    let off = is_disabled(&manifest::read_disabled(&client.plugins), &name);
    out.push(format!("turned off in disabled.txt: {}", if off { "yes" } else { "no" }));
    match recorded {
        Some(record) => {
            out.push(format!("recorded state: {}{}", record.state, parenthesised(&record.reason)));
            if !record.resolved.is_empty() {
                out.push(format!("resolved dependencies: {}", record.resolved.replace(',', ", ").replace('=', " ")));
            }
        }
        None => out.push("recorded state: - (not in status.txt)".into()),
    }
    out.push(format!("predicted state: {}{}", prediction.state.as_str(), parenthesised(&prediction.reason)));
    for note in freshness(&client.dir, &client.plugins, &status, processes).notes {
        out.push(format!("status.txt: {note}"));
    }
    Ok(EXIT_OK)
}
