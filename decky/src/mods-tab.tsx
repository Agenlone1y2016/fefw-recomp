// SPDX-License-Identifier: GPL-3.0-or-later
// The Mods tab rendered inside the Steam game page for the fefw-recomp shortcut.
import {
  ConfirmModal,
  DialogBody,
  DialogButton,
  DialogControlsSection,
  DialogControlsSectionHeader,
  DialogHeader,
  Field,
  Focusable,
  ModalRoot,
  showModal,
  ToggleField,
} from "@decky/ui";
import { useEffect, useState } from "react";
import { FaArrowDown, FaArrowUp, FaExclamationTriangle, FaPuzzlePiece, FaTrash } from "react-icons/fa";
import { JobProgress, TabContainer } from "./game-tabs";
import {
  applyFolderRename,
  conflictCount,
  formatBytes,
  modBadges,
  topLevelMoveOrder,
  topLevelPosition,
  type ConflictGroup,
  type ModEntry,
} from "./mods";
import type { SleepStatus } from "./sleep";
import {
  applyDeleteMod,
  applyReorderMods,
  applySetDllMods,
  applyToggleMod,
  busyText,
  refreshMods,
  startJob,
  useStore,
} from "./store";

const MAX_SHOWN_CONFLICT_FILES = 5;

function badgeStyle(accent: "default" | "warn" | "error" | "muted" = "default") {
  const palette = {
    default: { background: "rgba(123, 102, 212, 0.28)", color: "#e6e0ff" },
    warn: { background: "rgba(234, 179, 8, 0.22)", color: "#fde047" },
    error: { background: "rgba(239, 68, 68, 0.25)", color: "#fca5a5" },
    muted: { background: "rgba(255, 255, 255, 0.10)", color: "rgba(255, 255, 255, 0.72)" },
  }[accent];
  return {
    display: "inline-block",
    padding: "2px 7px",
    borderRadius: "4px",
    fontSize: "11px",
    fontWeight: 600,
    letterSpacing: "0.02em",
    ...palette,
  };
}

function ConflictList({ title, groups }: { title: string; groups: readonly ConflictGroup[] }) {
  if (!groups.length) return null;
  return (
    <div style={{ marginTop: "8px" }}>
      <div style={{ fontSize: "12px", fontWeight: 600, color: "rgba(255, 255, 255, 0.85)", marginBottom: "4px" }}>
        {title}
      </div>
      {groups.map((g) => {
        const shown = g.files.slice(0, MAX_SHOWN_CONFLICT_FILES);
        const remaining = Math.max(0, g.total_files - shown.length);
        return (
          <div
            key={g.mod_folder}
            style={{
              background: "rgba(255, 255, 255, 0.05)",
              borderRadius: "6px",
              padding: "8px 10px",
              marginBottom: "6px",
              fontSize: "12px",
            }}
          >
            <div style={{ fontWeight: 600, marginBottom: "4px" }}>
              {g.mod_name} ({g.total_files} {g.total_files === 1 ? "file" : "files"})
            </div>
            {shown.map((file) => (
              <div
                key={file}
                style={{
                  fontFamily: "monospace",
                  fontSize: "11px",
                  color: "rgba(255, 255, 255, 0.7)",
                  overflowWrap: "anywhere",
                }}
              >
                {file}
              </div>
            ))}
            {remaining > 0 && (
              <div style={{ fontSize: "11px", color: "rgba(255, 255, 255, 0.55)", marginTop: "2px" }}>
                …and {remaining} more
              </div>
            )}
          </div>
        );
      })}
    </div>
  );
}

function ModDetailsModal({ initialFolder, closeModal }: { initialFolder: string; closeModal?: () => void }) {
  const { state, saving, checking } = useStore();
  const [trackedFolder, setTrackedFolder] = useState(initialFolder);

  const mods = state?.mods?.mods ?? [];
  const mod = mods.find((m) => m.folder === trackedFolder);

  const disabled = saving || checking || !!state?.job || state?.status?.busy === "job";

  if (!mod) {
    return (
      <ModalRoot closeModal={closeModal}>
        <DialogHeader>Mod removed</DialogHeader>
        <DialogBody>
          <Field label="This mod is no longer in the mods folder." bottomSeparator="none">
            <DialogButton onClick={() => closeModal?.()}>Close</DialogButton>
          </Field>
        </DialogBody>
      </ModalRoot>
    );
  }

  const badges = modBadges(mod);
  const pos = topLevelPosition(mods, mod.folder);
  const moveUpOrder = topLevelMoveOrder(mods, mod.folder, -1);
  const moveDownOrder = topLevelMoveOrder(mods, mod.folder, 1);

  const confirmDelete = () => {
    showModal(
      <ConfirmModal
        strTitle={`Delete ${mod.name}?`}
        strDescription={`This permanently deletes "${mod.folder}" from the mods folder and cannot be undone.`}
        strOKButtonText="Delete mod"
        strCancelButtonText="Cancel"
        bDestructiveWarning
        onOK={() => {
          void applyDeleteMod(mod.folder).then(() => closeModal?.());
        }}
      />,
    );
  };

  return (
    <ModalRoot closeModal={closeModal}>
      <DialogHeader>{mod.name}</DialogHeader>
      <DialogBody>
        <div style={{ display: "flex", gap: "12px", alignItems: "center", marginBottom: "12px" }}>
          {mod.thumb_data_url ? (
            <img
              src={mod.thumb_data_url}
              alt=""
              style={{ width: "96px", height: "54px", objectFit: "cover", borderRadius: "6px", flexShrink: 0 }}
            />
          ) : (
            <div
              style={{
                width: "96px",
                height: "54px",
                borderRadius: "6px",
                background: "rgba(255, 255, 255, 0.08)",
                display: "flex",
                alignItems: "center",
                justifyContent: "center",
                flexShrink: 0,
              }}
            >
              <FaPuzzlePiece size={22} style={{ opacity: 0.6 }} />
            </div>
          )}
          <div style={{ minWidth: 0, flex: 1 }}>
            <div style={{ display: "flex", flexWrap: "wrap", gap: "6px", marginBottom: "4px" }}>
              {!mod.enabled && <span style={badgeStyle("muted")}>Disabled</span>}
              {badges.map((b) => (
                <span key={b} style={badgeStyle(b === "DLL" ? "warn" : "default")}>
                  {b}
                </span>
              ))}
              {mod.needs_rebuild && <span style={badgeStyle("warn")}>Rebuild needed</span>}
              {mod.sites_error && <span style={badgeStyle("error")}>Sites error</span>}
            </div>
            <div style={{ fontSize: "12px", color: "rgba(255, 255, 255, 0.72)", overflowWrap: "anywhere" }}>
              {[
                mod.version ? `v${mod.version}` : null,
                mod.author ? `by ${mod.author}` : null,
                `${mod.file_count} ${mod.file_count === 1 ? "file" : "files"}`,
                formatBytes(mod.size_bytes),
              ]
                .filter(Boolean)
                .join(" · ")}
            </div>
            <div style={{ fontSize: "11px", fontFamily: "monospace", color: "rgba(255, 255, 255, 0.55)", overflowWrap: "anywhere" }}>
              {mod.folder}
            </div>
          </div>
        </div>

        {mod.description && (
          <div
            style={{
              fontSize: "13px",
              color: "rgba(255, 255, 255, 0.85)",
              marginBottom: "12px",
              whiteSpace: "pre-wrap",
              overflowWrap: "anywhere",
            }}
          >
            {mod.description}
          </div>
        )}

        {mod.sites_error && (
          <div
            style={{
              background: "rgba(239, 68, 68, 0.16)",
              border: "1px solid rgba(239, 68, 68, 0.4)",
              borderRadius: "6px",
              padding: "8px 10px",
              marginBottom: "12px",
              fontSize: "12px",
              color: "#fecaca",
              overflowWrap: "anywhere",
            }}
          >
            <strong>Hook sites error:</strong> {mod.sites_error}
          </div>
        )}

        <ToggleField
          label="Enabled"
          description={mod.enabled ? "Loaded when the game starts." : "Skipped when the game starts (_ prefix)."}
          checked={mod.enabled}
          disabled={disabled}
          onChange={(on: boolean) => {
            const folder = mod.folder;
            void applyToggleMod(folder, on).then((renames) => setTrackedFolder(applyFolderRename(folder, renames)));
          }}
          bottomSeparator="standard"
        />

        {pos && pos.total > 1 && (
          <Field
            label={`Load order (#${pos.index + 1} of ${pos.total})`}
            description="Later mods override earlier ones when both modify the same RomFS file."
            bottomSeparator="standard"
          >
            <Focusable flow-children="row" style={{ display: "flex", gap: "8px" }}>
              <DialogButton
                style={{ minWidth: "unset", padding: "8px 14px" }}
                disabled={disabled || !moveUpOrder}
                onClick={() => {
                  if (!moveUpOrder) return;
                  const folder = mod.folder;
                  void applyReorderMods(moveUpOrder).then((renames) => setTrackedFolder(applyFolderRename(folder, renames)));
                }}
              >
                <FaArrowUp style={{ marginRight: "6px" }} />
                Up
              </DialogButton>
              <DialogButton
                style={{ minWidth: "unset", padding: "8px 14px" }}
                disabled={disabled || !moveDownOrder}
                onClick={() => {
                  if (!moveDownOrder) return;
                  const folder = mod.folder;
                  void applyReorderMods(moveDownOrder).then((renames) => setTrackedFolder(applyFolderRename(folder, renames)));
                }}
              >
                <FaArrowDown style={{ marginRight: "6px" }} />
                Down
              </DialogButton>
            </Focusable>
          </Field>
        )}

        {(mod.overridden_by.length > 0 || mod.overrides.length > 0) && (
          <div style={{ margin: "10px 0 12px" }}>
            <ConflictList title="Overridden by later mods" groups={mod.overridden_by} />
            <ConflictList title="Overrides earlier mods" groups={mod.overrides} />
          </div>
        )}

        <Focusable flow-children="row" style={{ display: "flex", gap: "10px", marginTop: "12px", justifyContent: "space-between" }}>
          <DialogButton
            style={{ minWidth: "unset", padding: "8px 16px" }}
            disabled={disabled}
            onClick={confirmDelete}
          >
            <FaTrash style={{ marginRight: "6px" }} />
            Delete
          </DialogButton>
          <DialogButton style={{ minWidth: "unset", padding: "8px 20px" }} onClick={() => closeModal?.()}>
            Close
          </DialogButton>
        </Focusable>
      </DialogBody>
    </ModalRoot>
  );
}

function ModRow({ mod, disabled, isLast }: { mod: ModEntry; disabled: boolean; isLast: boolean }) {
  const badges = modBadges(mod);
  const overriddenCount = conflictCount(mod.overridden_by);
  const overridesCount = conflictCount(mod.overrides);
  const totalConflicts = overriddenCount + overridesCount;

  const metaParts = [
    mod.version ? `v${mod.version}` : null,
    mod.author ?? null,
    `${mod.file_count} ${mod.file_count === 1 ? "file" : "files"}`,
    formatBytes(mod.size_bytes),
  ].filter(Boolean);

  return (
    <Field
      label={
        <div style={{ display: "flex", alignItems: "center", gap: "12px", opacity: mod.enabled ? 1 : 0.6 }}>
          {mod.thumb_data_url ? (
            <img
              src={mod.thumb_data_url}
              alt=""
              style={{ width: "64px", height: "36px", objectFit: "cover", borderRadius: "4px", flexShrink: 0 }}
            />
          ) : (
            <div
              style={{
                width: "64px",
                height: "36px",
                borderRadius: "4px",
                background: "rgba(255, 255, 255, 0.08)",
                display: "flex",
                alignItems: "center",
                justifyContent: "center",
                flexShrink: 0,
              }}
            >
              <FaPuzzlePiece size={16} style={{ opacity: 0.6 }} />
            </div>
          )}
          <div style={{ minWidth: 0 }}>
            <div style={{ display: "flex", flexWrap: "wrap", alignItems: "center", gap: "6px" }}>
              <span style={{ fontWeight: 500 }}>{mod.name}</span>
              {!mod.enabled && <span style={badgeStyle("muted")}>Disabled</span>}
              {badges.map((b) => (
                <span key={b} style={badgeStyle(b === "DLL" ? "warn" : "default")}>
                  {b}
                </span>
              ))}
              {mod.needs_rebuild && <span style={badgeStyle("warn")}>Rebuild</span>}
              {mod.sites_error && (
                <span style={badgeStyle("error")}>
                  <FaExclamationTriangle style={{ marginRight: "4px", verticalAlign: "-1px" }} />
                  Sites error
                </span>
              )}
              {totalConflicts > 0 && (
                <span style={badgeStyle(overriddenCount > 0 ? "warn" : "muted")}>
                  {totalConflicts} {totalConflicts === 1 ? "conflict" : "conflicts"}
                </span>
              )}
            </div>
            <div style={{ fontSize: "12px", color: "rgba(255, 255, 255, 0.62)", marginTop: "2px" }}>
              {metaParts.join(" · ")}
            </div>
          </div>
        </div>
      }
      bottomSeparator={isLast ? "none" : "standard"}
    >
      <DialogButton
        style={{ minWidth: "unset", padding: "8px 16px" }}
        disabled={disabled}
        onClick={() => showModal(<ModDetailsModal initialFolder={mod.folder} />)}
      >
        Manage
      </DialogButton>
    </Field>
  );
}

export function ModsTab({ sleep }: { sleep: () => SleepStatus }) {
  const { state, checking, saving } = useStore();

  useEffect(() => {
    if (state?.install_dir && !state.job && !state.mods) {
      void refreshMods();
    }
  }, [state?.install_dir]);

  if (!state) {
    return (
      <TabContainer>
        <DialogControlsSection>
          <Field label="Loading..." bottomSeparator="none" />
        </DialogControlsSection>
      </TabContainer>
    );
  }

  const { status, job, error, mods } = state;
  const busy = busyText(status);
  const controlsDisabled = saving || checking || !!job || status?.busy === "job";

  const unavailableDescription = !state.install_dir
    ? "Choose the game's folder in Setup first."
    : checking || saving
      ? "Loading installed mods…"
      : "Update the launcher to a release that supports --mods-list to manage mods here.";

  return (
    <TabContainer>
      {job && <JobProgress state={state} sleep={sleep} />}

      {error && (
        <DialogControlsSection>
          <Field label="Error" description={error} bottomSeparator="none" />
        </DialogControlsSection>
      )}

      {mods ? (
        <>
          {mods.rebuild_needed && !job && (
            <DialogControlsSection>
              <DialogControlsSectionHeader>Rebuild needed</DialogControlsSectionHeader>
              <Field
                label="Enabled mods require a rebuild"
                description="One or more enabled mods include hook sites or ExeFS patches that are not yet in fefw.exe."
                bottomSeparator="none"
              >
                <DialogButton onClick={() => void startJob("rebuild")} disabled={!!busy || checking || saving}>
                  Build the game
                </DialogButton>
              </Field>
            </DialogControlsSection>
          )}

          <DialogControlsSection>
            <DialogControlsSectionHeader>Mod settings</DialogControlsSectionHeader>
            <ToggleField
              label="Allow DLL mods"
              description="Enables [fs] dll_mods in fefw.ini. Only turn this on for DLL mods you trust."
              checked={mods.dll_mods}
              disabled={controlsDisabled}
              onChange={(on: boolean) => void applySetDllMods(on)}
              bottomSeparator="standard"
            />
            <Field label="Mods folder" description={mods.mods_dir} bottomSeparator="none">
              <DialogButton
                style={{ minWidth: "unset", padding: "8px 16px" }}
                disabled={controlsDisabled}
                onClick={() => void refreshMods()}
              >
                {saving ? "Refreshing…" : "Refresh"}
              </DialogButton>
            </Field>
          </DialogControlsSection>

          <DialogControlsSection>
            <DialogControlsSectionHeader>
              {mods.mods.length > 0 ? `Installed mods (${mods.mods.length})` : "Installed mods"}
            </DialogControlsSectionHeader>
            {mods.mods.length > 0 ? (
              mods.mods.map((mod, idx) => (
                <ModRow
                  key={mod.folder}
                  mod={mod}
                  disabled={controlsDisabled}
                  isLast={idx === mods.mods.length - 1}
                />
              ))
            ) : (
              <Field
                label="No mods installed"
                description={`Add mod folders to ${mods.mods_dir} or install them from the launcher in Desktop Mode.`}
                bottomSeparator="none"
              />
            )}
          </DialogControlsSection>
        </>
      ) : (
        <DialogControlsSection>
          <DialogControlsSectionHeader>Mods</DialogControlsSectionHeader>
          <Field
            label={checking || saving ? "Loading mods" : "Mods unavailable"}
            description={unavailableDescription}
            bottomSeparator="none"
          />
        </DialogControlsSection>
      )}
    </TabContainer>
  );
}
