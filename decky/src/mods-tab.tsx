// SPDX-License-Identifier: GPL-3.0-or-later
// The Mods tab rendered inside the Steam game page for the fefw-recomp shortcut.
import {
  ConfirmModal,
  DialogBody,
  DialogButton,
  DialogControlsSection,
  DialogHeader,
  Field,
  Focusable,
  ModalRoot,
  Navigation,
  showModal,
  TextField,
  ToggleField,
} from "@decky/ui";
import { useEffect, useRef, useState, type ChangeEvent } from "react";
import { FaArrowDown, FaArrowUp, FaExclamationTriangle, FaFileArchive, FaFolderOpen, FaGlobe, FaPuzzlePiece, FaTrash } from "react-icons/fa";
import { JobProgress, SectionHeading, TabContainer } from "./game-tabs";
import {
  applyFolderRename,
  conflictCount,
  findExistingModMatch,
  formatBytes,
  initialInstallDraft,
  modBadges,
  topLevelMoveOrder,
  topLevelPosition,
  validateInstallDraft,
  type ConflictGroup,
  type InstallDraftItem,
  type InstallPreview,
  type ModEntry,
} from "./mods";
import type { SleepStatus } from "./sleep";
import {
  applyDeleteMod,
  applyInstallStagedMods,
  applyReorderMods,
  applySetDllMods,
  applyToggleMod,
  busyText,
  discardModInstall,
  markReturnToModsTab,
  MODS_BROWSE_ROUTE,
  pickAndInspectMod,
  refreshMods,
  startJob,
  useStore,
} from "./store";

const MAX_SHOWN_CONFLICT_FILES = 5;
const COMPACT_BTN = { width: "auto", minWidth: "unset", whiteSpace: "nowrap" as const };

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
                style={{ ...COMPACT_BTN, padding: "8px 14px" }}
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
                style={{ ...COMPACT_BTN, padding: "8px 14px" }}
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
            style={{ ...COMPACT_BTN, padding: "8px 16px" }}
            disabled={disabled}
            onClick={confirmDelete}
          >
            <FaTrash style={{ marginRight: "6px" }} />
            Delete
          </DialogButton>
          <DialogButton style={{ ...COMPACT_BTN, padding: "8px 20px" }} onClick={() => closeModal?.()}>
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
        style={{ ...COMPACT_BTN, padding: "8px 16px" }}
        disabled={disabled}
        onClick={() => showModal(<ModDetailsModal initialFolder={mod.folder} />)}
      >
        Manage
      </DialogButton>
    </Field>
  );
}

export function InstallPreviewModal({
  preview,
  closeModal,
  onInstalled,
  onError,
}: {
  preview: InstallPreview;
  closeModal?: () => void;
  onInstalled?: () => void;
  onError?: (message: string) => void;
}) {
  const { state, saving } = useStore();
  const [items, setItems] = useState<InstallDraftItem[]>(() => initialInstallDraft(preview));
  const finishedRef = useRef(false);

  // Clean up staged temp files if the modal is dismissed with B / Esc without installing.
  useEffect(() => {
    return () => {
      if (!finishedRef.current) {
        void discardModInstall(preview.session_id);
      }
    };
  }, [preview.session_id]);

  const installedMods = state?.mods?.mods ?? [];
  const multiple = preview.candidates.length > 1;
  const validationError = validateInstallDraft(items, installedMods);
  const selectedItems = items.filter((i) => i.checked);
  const hasSelectedDll = preview.candidates.some(
    (c, idx) => items[idx]?.checked && c.has_dll,
  );

  const updateItem = (idx: number, patch: Partial<InstallDraftItem>) => {
    setItems((prev) => prev.map((it, i) => (i === idx ? { ...it, ...patch } : it)));
  };

  const handleInstall = async () => {
    if (validationError || saving) return;
    const selections = selectedItems.map((i) => ({
      id: i.id,
      target_name: i.target_name.trim(),
      replace_existing: i.replace_existing,
    }));
    // install_session always consumes and cleans up the staged session (even on error),
    // so close the preview modal on both success and failure rather than leaving an expired session open.
    finishedRef.current = true;
    const next = await applyInstallStagedMods(preview.session_id, selections);
    if (next.error) {
      onError?.(next.error);
      closeModal?.();
      return;
    }
    onInstalled?.();
    closeModal?.();
  };

  const handleCancel = () => {
    finishedRef.current = true;
    void discardModInstall(preview.session_id);
    closeModal?.();
  };

  return (
    <ModalRoot closeModal={handleCancel}>
      <DialogHeader>Install from {preview.source_name}</DialogHeader>
      <DialogBody>
        {(preview.has_any_dll || hasSelectedDll) && (
          <div
            style={{
              background: "rgba(234, 179, 8, 0.16)",
              border: "1px solid rgba(234, 179, 8, 0.4)",
              borderRadius: "6px",
              padding: "10px 12px",
              marginBottom: "12px",
              fontSize: "12.5px",
              color: "#fef08a",
              lineHeight: 1.4,
            }}
          >
            <strong>DLL mod warning:</strong> This package includes native DLL code that runs with your full user
            permissions. Only install DLL mods from sources you trust.
          </div>
        )}

        {preview.candidates.map((cand, idx) => {
          const item = items[idx];
          if (!item) return null;
          const badges = modBadges(cand);
          const existingMatch = findExistingModMatch(installedMods, item.target_name);
          const meta = [
            cand.version ? `v${cand.version}` : null,
            cand.author ? `by ${cand.author}` : null,
            `${cand.file_count} ${cand.file_count === 1 ? "file" : "files"}`,
            formatBytes(cand.size_bytes),
          ]
            .filter(Boolean)
            .join(" · ");

          return (
            <div
              key={cand.id}
              style={{
                background: "rgba(255, 255, 255, 0.04)",
                borderRadius: "6px",
                padding: "10px 14px",
                marginBottom: "10px",
                opacity: item.checked ? 1 : 0.55,
              }}
            >
              {multiple ? (
                <ToggleField
                  label={cand.name}
                  description={meta}
                  checked={item.checked}
                  disabled={saving}
                  onChange={(on: boolean) => updateItem(idx, { checked: on })}
                  bottomSeparator={item.checked ? "standard" : "none"}
                />
              ) : (
                <div style={{ marginBottom: "8px" }}>
                  <div style={{ fontSize: "15px", fontWeight: 600 }}>{cand.name}</div>
                  <div style={{ fontSize: "12px", color: "rgba(255, 255, 255, 0.65)", marginTop: "2px" }}>{meta}</div>
                </div>
              )}

              {item.checked && (
                <>
                  {badges.length > 0 && (
                    <div style={{ display: "flex", flexWrap: "wrap", gap: "6px", marginBottom: "8px" }}>
                      {badges.map((b) => (
                        <span key={b} style={badgeStyle(b === "DLL" ? "warn" : "default")}>
                          {b}
                        </span>
                      ))}
                    </div>
                  )}
                  <TextField
                    label="Folder name"
                    value={item.target_name}
                    disabled={saving}
                    onChange={(e: ChangeEvent<HTMLInputElement>) => {
                      const nextName = e.target.value;
                      const match = findExistingModMatch(installedMods, nextName);
                      updateItem(idx, {
                        target_name: nextName,
                        replace_existing: match ? item.replace_existing : false,
                      });
                    }}
                  />
                  {existingMatch && (
                    <ToggleField
                      label={`Replace existing (${existingMatch})`}
                      description="Overwrites the installed mod with this version, keeping its load-order slot."
                      checked={item.replace_existing}
                      disabled={saving}
                      onChange={(on: boolean) => updateItem(idx, { replace_existing: on })}
                      bottomSeparator="none"
                    />
                  )}
                </>
              )}
            </div>
          );
        })}

        {validationError && (
          <div style={{ fontSize: "12.5px", color: "#fde047", marginBottom: "10px" }}>{validationError}</div>
        )}

        <Focusable flow-children="row" style={{ display: "flex", gap: "10px", justifyContent: "flex-end", marginTop: "12px" }}>
          <DialogButton style={{ ...COMPACT_BTN, padding: "8px 16px" }} disabled={saving} onClick={handleCancel}>
            Cancel
          </DialogButton>
          <DialogButton
            style={{ ...COMPACT_BTN, padding: "8px 20px" }}
            disabled={saving || !!validationError}
            onClick={() => void handleInstall()}
          >
            {saving
              ? "Installing…"
              : `Install ${selectedItems.length} ${selectedItems.length === 1 ? "mod" : "mods"}`}
          </DialogButton>
        </Focusable>
      </DialogBody>
    </ModalRoot>
  );
}

export function ModsTab({ sleep }: { sleep: () => SleepStatus }) {
  const { state, checking, saving } = useStore();
  const [inspectError, setInspectError] = useState<string | null>(null);
  const [inspecting, setInspecting] = useState(false);

  useEffect(() => {
    if (state?.install_dir && !state.job && !state.mods) {
      void refreshMods();
    }
  }, [state?.install_dir]);

  const handleInstallPick = async (mode: "archive" | "folder") => {
    setInspectError(null);
    setInspecting(true);
    try {
      const res = await pickAndInspectMod(mode);
      if (res.cancelled) return;
      if (res.error || !res.preview) {
        setInspectError(res.error || "Could not inspect the selected mod.");
        return;
      }
      showModal(<InstallPreviewModal preview={res.preview} onError={(msg) => setInspectError(msg)} />);
    } finally {
      setInspecting(false);
    }
  };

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
  const controlsDisabled = saving || checking || inspecting || !!job || status?.busy === "job";

  const unavailableDescription = !state.install_dir
    ? "Choose the game's folder in Setup first."
    : checking || saving
      ? "Loading installed mods…"
      : "Update the launcher to a release that supports --mods-list to manage mods here.";

  return (
    <TabContainer>
      {job && <JobProgress state={state} sleep={sleep} />}

      {(error || inspectError) && (
        <DialogControlsSection>
          <Field label="Error" description={inspectError || error} bottomSeparator="none" />
        </DialogControlsSection>
      )}

      {mods ? (
        <>
          {mods.rebuild_needed && !job && (
            <DialogControlsSection>
              <SectionHeading first>Rebuild needed</SectionHeading>
              <Field
                label="Enabled mods require a rebuild"
                description="One or more enabled mods include hook sites or ExeFS patches that are not yet in fefw.exe."
                bottomSeparator="none"
              >
                <DialogButton onClick={() => void startJob("rebuild")} disabled={!!busy || checking || saving || inspecting}>
                  Build the game
                </DialogButton>
              </Field>
            </DialogControlsSection>
          )}

          <DialogControlsSection>
            <SectionHeading first={!mods.rebuild_needed && !job && !error && !inspectError}>Get mods</SectionHeading>
            <Field
              label="Browse online catalog"
              description="Discover and install mods from the Featured registry and GameBanana."
              bottomSeparator="standard"
            >
              <DialogButton
                style={{ ...COMPACT_BTN, padding: "8px 16px" }}
                disabled={controlsDisabled}
                onClick={() => {
                  markReturnToModsTab();
                  Navigation.Navigate(MODS_BROWSE_ROUTE);
                }}
              >
                <FaGlobe style={{ marginRight: "6px" }} />
                Browse mods
              </DialogButton>
            </Field>
            <Field
              label={inspecting ? "Inspecting mod package…" : "Install from local files"}
              description="Install from a .zip, .7z, or .rar archive, or an extracted mod folder."
              childrenContainerWidth="max"
              bottomSeparator="none"
            >
              <Focusable flow-children="row" style={{ display: "flex", gap: "8px", justifyContent: "flex-end" }}>
                <DialogButton
                  style={{ ...COMPACT_BTN, padding: "8px 14px", flexShrink: 0 }}
                  disabled={controlsDisabled}
                  onClick={() => void handleInstallPick("archive")}
                >
                  <span style={{ display: "inline-flex", alignItems: "center", whiteSpace: "nowrap" }}>
                    <FaFileArchive style={{ marginRight: "6px", flexShrink: 0 }} />
                    From archive
                  </span>
                </DialogButton>
                <DialogButton
                  style={{ ...COMPACT_BTN, padding: "8px 14px", flexShrink: 0 }}
                  disabled={controlsDisabled}
                  onClick={() => void handleInstallPick("folder")}
                >
                  <span style={{ display: "inline-flex", alignItems: "center", whiteSpace: "nowrap" }}>
                    <FaFolderOpen style={{ marginRight: "6px", flexShrink: 0 }} />
                    From folder
                  </span>
                </DialogButton>
              </Focusable>
            </Field>
          </DialogControlsSection>

          <DialogControlsSection>
            <SectionHeading>
              {mods.mods.length > 0 ? `Installed mods (${mods.mods.length})` : "Installed mods"}
            </SectionHeading>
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
                description={`Add mod folders to ${mods.mods_dir} or install them above.`}
                bottomSeparator="none"
              />
            )}
          </DialogControlsSection>

          <DialogControlsSection>
            <SectionHeading>Mod settings</SectionHeading>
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
                style={{ ...COMPACT_BTN, padding: "8px 16px" }}
                disabled={controlsDisabled}
                onClick={() => void refreshMods()}
              >
                {saving ? "Refreshing…" : "Refresh"}
              </DialogButton>
            </Field>
          </DialogControlsSection>
        </>
      ) : (
        <DialogControlsSection>
          <SectionHeading first={!job && !error && !inspectError}>Mods</SectionHeading>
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
