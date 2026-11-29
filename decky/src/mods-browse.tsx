// SPDX-License-Identifier: GPL-3.0-or-later
// Full-screen Browse Mods route (/fefw-recomp/mods/browse) for GameBanana and the curated registry.
import { addEventListener, removeEventListener } from "@decky/api";
import {
  DialogBody,
  DialogButton,
  DialogControlsSection,
  DialogHeader,
  DropdownItem,
  Field,
  Focusable,
  ModalRoot,
  Navigation,
  showModal,
  TextField,
} from "@decky/ui";
import { useEffect, useRef, useState, type ChangeEvent } from "react";
import {
  FaCheck,
  FaDownload,
  FaExclamationTriangle,
  FaExternalLinkAlt,
  FaGlobe,
  FaPuzzlePiece,
  FaSearch,
  FaStar,
} from "react-icons/fa";
import {
  formatBytes,
  formatCount,
  installedStatusFor,
  mergeBrowseItems,
  type BrowseFile,
  type BrowseModDetail,
  type BrowseModItem,
  type ModDownloadProgress,
} from "./mods";
import { SectionHeading } from "./game-tabs";
import { InstallPreviewModal } from "./mods-tab";
import { ProgressTrack } from "./progress-bar";
import { browseMods, discardModInstall, downloadMod, modDetail, useStore } from "./store";

const SOURCE_OPTIONS = [
  { data: "all", label: "All sources" },
  { data: "registry", label: "Featured" },
  { data: "gamebanana", label: "GameBanana" },
];

const SORT_OPTIONS = [
  { data: "popular", label: "Most popular" },
  { data: "updated", label: "Recently updated" },
  { data: "newest", label: "Newest" },
  { data: "downloads", label: "Most downloads" },
];

const COMPACT_BTN = { width: "auto", minWidth: "unset", whiteSpace: "nowrap" as const };
const DESC_COLLAPSE_CHARS = 260;
let nextDownloadSeq = 1;

function truncateDescription(text: string): { shown: string; truncated: boolean } {
  const trimmed = text.trim();
  if (trimmed.length <= DESC_COLLAPSE_CHARS) return { shown: trimmed, truncated: false };
  const cut = trimmed.slice(0, DESC_COLLAPSE_CHARS);
  const lastSpace = cut.lastIndexOf(" ");
  const clean = lastSpace > DESC_COLLAPSE_CHARS - 50 ? cut.slice(0, lastSpace) : cut;
  return { shown: `${clean.trimEnd()}…`, truncated: true };
}

function tagStyle(accent: "featured" | "installed" | "update" | "muted" = "muted") {
  const palette = {
    featured: { background: "rgba(123, 102, 212, 0.30)", color: "#e6e0ff" },
    installed: { background: "rgba(34, 197, 94, 0.22)", color: "#86efac" },
    update: { background: "rgba(234, 179, 8, 0.24)", color: "#fde047" },
    muted: { background: "rgba(255, 255, 255, 0.10)", color: "rgba(255, 255, 255, 0.72)" },
  }[accent];
  return {
    display: "inline-block",
    padding: "2px 7px",
    borderRadius: "4px",
    fontSize: "11px",
    fontWeight: 600,
    ...palette,
  };
}

function BrowseDetailModal({
  item,
  closeModal,
  onInstallError,
}: {
  item: BrowseModItem;
  closeModal?: () => void;
  onInstallError?: (message: string) => void;
}) {
  const { state } = useStore();
  const [detail, setDetail] = useState<BrowseModDetail | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const [shotIdx, setShotIdx] = useState(0);
  const [descExpanded, setDescExpanded] = useState(false);
  const [downloadingId, setDownloadingId] = useState<string | null>(null);
  const [progress, setProgress] = useState<ModDownloadProgress | null>(null);
  const activeDownloadReqRef = useRef<string | null>(null);
  const mountedRef = useRef(true);
  const topAnchorRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => {
    mountedRef.current = true;
    return () => {
      mountedRef.current = false;
    };
  }, []);

  // Keep the modal scrolled to the top on open and when details finish loading,
  // instead of letting Steam auto-focus the Files Download button at the bottom.
  useEffect(() => {
    const el = topAnchorRef.current;
    if (!el) return;
    el.focus({ preventScroll: true });
    let parent = el.parentElement;
    while (parent) {
      if (parent.scrollTop > 0) parent.scrollTop = 0;
      parent = parent.parentElement;
    }
  }, [loading]);

  useEffect(() => {
    let active = true;
    setLoading(true);
    setError(null);
    void modDetail(item.source, item.id).then((res) => {
      if (!active) return;
      setLoading(false);
      if (res.error || !res.detail) {
        setError(res.error || "Could not load mod details.");
      } else {
        setDetail(res.detail);
      }
    });
    return () => {
      active = false;
    };
  }, [item.source, item.id]);

  useEffect(() => {
    const listener = (prog: ModDownloadProgress) => {
      if (!mountedRef.current) return;
      if (!activeDownloadReqRef.current || prog.download_id !== activeDownloadReqRef.current) return;
      setProgress(prog);
    };
    addEventListener<[ModDownloadProgress]>("fefw_mod_download_progress", listener);
    return () => {
      removeEventListener("fefw_mod_download_progress", listener);
    };
  }, []);

  const installedMods = state?.mods?.mods ?? [];
  const status = installedStatusFor(detail?.item ?? item, installedMods);
  const busyJob = !!state?.job || state?.status?.busy === "job";

  const handleDownload = async (file: BrowseFile) => {
    if (downloadingId || busyJob) return;
    const reqId = `dl-${nextDownloadSeq++}`;
    activeDownloadReqRef.current = reqId;
    setError(null);
    setDownloadingId(file.id);
    setProgress({ download_id: reqId, file_id: file.id, done: 0, total: file.size_bytes, message: `Downloading ${file.name}` });
    const res = await downloadMod(detail?.item ?? item, file, reqId);
    if (activeDownloadReqRef.current === reqId) {
      activeDownloadReqRef.current = null;
    }
    if (!mountedRef.current) {
      if (res.preview) void discardModInstall(res.preview.session_id);
      return;
    }
    setDownloadingId(null);
    setProgress(null);
    if (res.error || !res.preview) {
      setError(res.error || "Download failed.");
      return;
    }
    closeModal?.();
    showModal(<InstallPreviewModal preview={res.preview} onError={onInstallError} />);
  };

  const screenshots = detail?.screenshots ?? [];
  const activeShot = screenshots[shotIdx] ?? item.thumbnail_url;
  const pageUrl = detail?.item?.page_url || item.page_url;
  const fullDesc = detail?.description || item.summary;
  const { shown: shortDesc, truncated: descTruncated } = truncateDescription(fullDesc);
  const pct =
    progress && progress.total > 0 ? Math.max(0, Math.min(100, Math.round((progress.done / progress.total) * 100))) : null;

  return (
    <ModalRoot closeModal={closeModal}>
      <style>{`.fefw-ghost-btn:not(.gpfocus):not(:focus):not(:hover) { background: transparent !important; color: #66c0f4 !important; }`}</style>
      <div ref={topAnchorRef} tabIndex={-1} style={{ outline: "none" }}>
        <DialogHeader>{detail?.item?.name ?? item.name}</DialogHeader>
      </div>
      <DialogBody>
        <div style={{ display: "flex", flexWrap: "wrap", alignItems: "center", gap: "8px", marginBottom: "10px" }}>
          {item.source === "registry" && (
            <span style={tagStyle("featured")}>
              <FaStar style={{ marginRight: "4px", verticalAlign: "-1px" }} />
              Featured
            </span>
          )}
          {status.updateAvailable ? (
            <span style={tagStyle("update")}>Update available</span>
          ) : status.installed ? (
            <span style={tagStyle("installed")}>
              <FaCheck style={{ marginRight: "4px", verticalAlign: "-1px" }} />
              Installed
            </span>
          ) : null}
          <span style={{ fontSize: "12.5px", color: "rgba(255, 255, 255, 0.7)" }}>
            {[
              item.version ? `v${item.version}` : null,
              item.author ? `by ${item.author}` : null,
              item.downloads != null ? `${formatCount(item.downloads)} downloads` : null,
              item.likes != null ? `${formatCount(item.likes)} likes` : null,
            ]
              .filter(Boolean)
              .join(" · ")}
          </span>
        </div>

        {activeShot && (
          <div style={{ marginBottom: "10px" }}>
            <img
              src={activeShot}
              alt=""
              style={{
                width: "100%",
                maxHeight: "240px",
                objectFit: "cover",
                borderRadius: "6px",
                background: "rgba(0, 0, 0, 0.25)",
              }}
            />
            {screenshots.length > 1 && (
              <Focusable
                flow-children="row"
                style={{ display: "flex", gap: "8px", marginTop: "8px", overflowX: "auto", padding: "4px 2px" }}
              >
                {screenshots.slice(0, 8).map((url, idx) => {
                  const active = idx === shotIdx;
                  return (
                    <DialogButton
                      key={url}
                      style={{
                        ...COMPACT_BTN,
                        padding: "4px",
                        borderRadius: "5px",
                        border: active ? "2px solid #1a9fff" : "2px solid transparent",
                      }}
                      onClick={() => setShotIdx(idx)}
                    >
                      <img
                        src={url}
                        alt=""
                        style={{ width: "76px", height: "44px", objectFit: "cover", borderRadius: "3px", display: "block" }}
                      />
                    </DialogButton>
                  );
                })}
              </Focusable>
            )}
          </div>
        )}

        {error && (
          <div
            style={{
              background: "rgba(239, 68, 68, 0.16)",
              border: "1px solid rgba(239, 68, 68, 0.4)",
              borderRadius: "6px",
              padding: "8px 10px",
              marginBottom: "10px",
              fontSize: "12.5px",
              color: "#fecaca",
              overflowWrap: "anywhere",
            }}
          >
            {error}
          </div>
        )}

        {loading ? (
          <Field label="Loading mod details…" bottomSeparator="none" />
        ) : (
          <>
            {fullDesc && (
              <div style={{ marginBottom: "14px" }}>
                <div
                  style={{
                    fontSize: "13px",
                    color: "rgba(255, 255, 255, 0.85)",
                    whiteSpace: "pre-wrap",
                    overflowWrap: "anywhere",
                    lineHeight: 1.45,
                  }}
                >
                  {descExpanded || !descTruncated ? fullDesc : shortDesc}
                </div>
                {descTruncated && (
                  <DialogButton
                    className="fefw-ghost-btn"
                    style={{
                      ...COMPACT_BTN,
                      padding: "4px 10px",
                      marginTop: "6px",
                      borderRadius: "4px",
                      fontSize: "12.5px",
                      fontWeight: 600,
                    }}
                    onClick={() => setDescExpanded((v) => !v)}
                  >
                    {descExpanded ? "Show less" : "Show more"}
                  </DialogButton>
                )}
              </div>
            )}

            {downloadingId && progress && (
              <div style={{ marginBottom: "12px" }}>
                <div style={{ fontSize: "12.5px", color: "#e8edf5", marginBottom: "6px" }}>
                  {progress.message || "Downloading…"}
                  {progress.total > 0 ? ` (${formatBytes(progress.done)} / ${formatBytes(progress.total)})` : ""}
                </div>
                <ProgressTrack pct={pct ?? 0} working={pct === null} />
              </div>
            )}

            <div style={{ fontSize: "12px", fontWeight: 700, letterSpacing: "0.06em", textTransform: "uppercase", color: "rgba(255, 255, 255, 0.55)", marginBottom: "6px" }}>
              Files
            </div>
            {detail && detail.files.length > 0 ? (
              detail.files.map((file, idx) => (
                <Field
                  key={file.id}
                  label={file.name}
                  description={[
                    file.size_bytes > 0 ? formatBytes(file.size_bytes) : null,
                    file.description || null,
                  ]
                    .filter(Boolean)
                    .join(" · ")}
                  bottomSeparator={idx === detail.files.length - 1 ? "none" : "standard"}
                >
                  <DialogButton
                    style={{ ...COMPACT_BTN, padding: "8px 14px" }}
                    disabled={!!downloadingId || busyJob}
                    onClick={() => void handleDownload(file)}
                  >
                    <FaDownload style={{ marginRight: "6px" }} />
                    {downloadingId === file.id
                      ? "Downloading…"
                      : status.updateAvailable
                        ? "Update"
                        : "Install"}
                  </DialogButton>
                </Field>
              ))
            ) : (
              <Field label="No downloadable files listed for this mod." bottomSeparator="none" />
            )}
          </>
        )}

        <Focusable
          flow-children="row"
          style={{ display: "flex", gap: "10px", justifyContent: "space-between", marginTop: "14px" }}
        >
          {pageUrl ? (
            <DialogButton
              style={{ ...COMPACT_BTN, padding: "8px 14px" }}
              onClick={() => {
                closeModal?.();
                Navigation.NavigateToExternalWeb(pageUrl);
              }}
            >
              <FaExternalLinkAlt style={{ marginRight: "6px" }} />
              Open page
            </DialogButton>
          ) : (
            <div />
          )}
          <DialogButton style={{ ...COMPACT_BTN, padding: "8px 20px" }} onClick={() => closeModal?.()}>
            Close
          </DialogButton>
        </Focusable>
      </DialogBody>
    </ModalRoot>
  );
}

export function ModsBrowsePage() {
  const { state } = useStore();
  const [source, setSource] = useState("all");
  const [sort, setSort] = useState("popular");
  const [searchInput, setSearchInput] = useState("");
  const [activeQuery, setActiveQuery] = useState("");
  const [items, setItems] = useState<BrowseModItem[]>([]);
  const [page, setPage] = useState(1);
  const [hasMore, setHasMore] = useState(false);
  const [loading, setLoading] = useState(true);
  const [loadingMore, setLoadingMore] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [warning, setWarning] = useState<string | null>(null);
  const reqSeqRef = useRef(0);

  const loadPage = async (nextSource: string, nextSort: string, nextQuery: string, nextPage: number, append: boolean) => {
    const seq = ++reqSeqRef.current;
    if (append) {
      setLoadingMore(true);
    } else {
      setLoading(true);
      setError(null);
      setWarning(null);
    }
    const res = await browseMods(nextSource, nextSort, nextQuery, nextPage);
    if (seq !== reqSeqRef.current) return;
    setLoading(false);
    setLoadingMore(false);
    if (res.error || !res.page) {
      setError(res.error || "Could not load mods.");
      return;
    }
    const p = res.page;
    setPage(p.page);
    setHasMore(p.has_more);
    setItems((prev) => (append ? mergeBrowseItems(prev, p.items) : mergeBrowseItems([], p.items)));
    const warnings = [p.registry_error, p.gamebanana_error].filter(Boolean) as string[];
    setWarning(warnings.length > 0 ? warnings.join(" · ") : null);
  };

  useEffect(() => {
    void loadPage(source, sort, activeQuery, 1, false);
  }, [source, sort, activeQuery]);

  const installedMods = state?.mods?.mods ?? [];

  return (
    <div
      style={{
        height: "100%",
        overflowY: "auto",
        padding: "44px 36px 64px",
        boxSizing: "border-box",
      }}
    >
      <Focusable flow-children="column" style={{ maxWidth: "1100px", margin: "0 auto" }}>
        <div
          style={{
            display: "flex",
            alignItems: "center",
            gap: "10px",
            marginBottom: "12px",
            whiteSpace: "nowrap",
          }}
        >
          <FaGlobe size={20} style={{ color: "#9b87f5", flexShrink: 0 }} />
          <div style={{ fontSize: "24px", fontWeight: 700, color: "#ffffff" }}>Browse mods</div>
        </div>

        <div
          role="region"
          aria-label="Compatibility notice"
          style={{
            display: "flex",
            alignItems: "flex-start",
            gap: "10px",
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
          <FaExclamationTriangle size={14} style={{ flexShrink: 0, marginTop: "2px", color: "#fde047" }} />
          <div>
            Not all mods shown here will work with the recomp. Check a mod&apos;s description and files for
            compatibility before installing.
          </div>
        </div>

        <DialogControlsSection>
          <Focusable
            flow-children="row"
            style={{
              display: "flex",
              alignItems: "center",
              gap: "10px",
              padding: "4px 0 10px",
            }}
          >
            <div style={{ flex: 1, minWidth: 0 }}>
              <TextField
                value={searchInput}
                onChange={(e: ChangeEvent<HTMLInputElement>) => setSearchInput(e.target.value)}
              />
            </div>
            <DialogButton
              style={{ ...COMPACT_BTN, padding: "9px 18px", flexShrink: 0 }}
              onClick={() => setActiveQuery(searchInput.trim())}
            >
              <FaSearch style={{ marginRight: "6px" }} />
              Search
            </DialogButton>
            {(searchInput || activeQuery) && (
              <DialogButton
                style={{ ...COMPACT_BTN, padding: "9px 14px", flexShrink: 0 }}
                onClick={() => {
                  setSearchInput("");
                  setActiveQuery("");
                }}
              >
                Clear
              </DialogButton>
            )}
          </Focusable>
          <Focusable
            flow-children="row"
            style={{
              display: "grid",
              gridTemplateColumns: "1fr 1fr",
              gap: "14px",
              alignItems: "stretch",
            }}
          >
            <div>
              <DropdownItem
                label="Source"
                rgOptions={SOURCE_OPTIONS}
                selectedOption={source}
                onChange={(opt) => setSource(String(opt.data))}
                bottomSeparator="none"
              />
            </div>
            <div>
              <DropdownItem
                label="Sort by"
                rgOptions={SORT_OPTIONS}
                selectedOption={sort}
                onChange={(opt) => setSort(String(opt.data))}
                bottomSeparator="none"
              />
            </div>
          </Focusable>
        </DialogControlsSection>

        {error && (
          <DialogControlsSection>
            <Field label="Could not load mods" description={error} bottomSeparator="none">
              <DialogButton
                style={{ ...COMPACT_BTN, padding: "8px 16px" }}
                onClick={() => void loadPage(source, sort, activeQuery, 1, false)}
              >
                Retry
              </DialogButton>
            </Field>
          </DialogControlsSection>
        )}

        {warning && (
          <DialogControlsSection>
            <Field label="Partial results" description={warning} bottomSeparator="none" />
          </DialogControlsSection>
        )}

        <SectionHeading>
          {loading ? "Loading mods…" : `Results (${items.length})`}
        </SectionHeading>

        <DialogControlsSection>
          {loading ? (
            <Field label="Fetching catalog from Featured registry &amp; GameBanana…" bottomSeparator="none" />
          ) : items.length === 0 ? (
            <Field
              label="No mods found"
              description={activeQuery ? `No results matched "${activeQuery}".` : "Try switching source or checking your connection."}
              bottomSeparator="none"
            />
          ) : (
            <>
              {items.map((item) => {
                const status = installedStatusFor(item, installedMods);
                const meta = [
                  item.version ? `v${item.version}` : null,
                  item.author ? `by ${item.author}` : null,
                  item.downloads != null ? `${formatCount(item.downloads)} downloads` : null,
                  item.likes != null ? `${formatCount(item.likes)} likes` : null,
                ]
                  .filter(Boolean)
                  .join(" · ");

                return (
                  <Focusable
                    key={`${item.source}:${item.id}`}
                    flow-children="row"
                    style={{
                      display: "flex",
                      alignItems: "center",
                      justifyContent: "space-between",
                      gap: "16px",
                      padding: "12px 16px",
                      marginBottom: "10px",
                      borderRadius: "4px",
                      background: "rgba(255, 255, 255, 0.055)",
                    }}
                  >
                    <div style={{ display: "flex", alignItems: "center", gap: "14px", minWidth: 0, flex: 1 }}>
                      {item.thumbnail_url ? (
                        <img
                          src={item.thumbnail_url}
                          alt=""
                          style={{ width: "104px", height: "58px", objectFit: "cover", borderRadius: "5px", flexShrink: 0 }}
                        />
                      ) : (
                        <div
                          style={{
                            width: "104px",
                            height: "58px",
                            borderRadius: "5px",
                            background: "rgba(255, 255, 255, 0.08)",
                            display: "flex",
                            alignItems: "center",
                            justifyContent: "center",
                            flexShrink: 0,
                          }}
                        >
                          <FaPuzzlePiece size={20} style={{ opacity: 0.6 }} />
                        </div>
                      )}
                      <div style={{ minWidth: 0, flex: 1 }}>
                        <div style={{ display: "flex", flexWrap: "wrap", alignItems: "center", gap: "6px" }}>
                          <span style={{ fontSize: "15px", fontWeight: 600, color: "#ffffff" }}>{item.name}</span>
                          {item.source === "registry" && (
                            <span style={tagStyle("featured")}>
                              <FaStar style={{ marginRight: "4px", verticalAlign: "-1px" }} />
                              Featured
                            </span>
                          )}
                          {status.updateAvailable ? (
                            <span style={tagStyle("update")}>Update</span>
                          ) : status.installed ? (
                            <span style={tagStyle("installed")}>Installed</span>
                          ) : null}
                        </div>
                        {meta && (
                          <div style={{ fontSize: "12.5px", color: "rgba(255, 255, 255, 0.65)", marginTop: "3px" }}>
                            {meta}
                          </div>
                        )}
                        {item.summary && (
                          <div
                            style={{
                              fontSize: "12.5px",
                              color: "rgba(255, 255, 255, 0.78)",
                              marginTop: "4px",
                              overflowWrap: "anywhere",
                            }}
                          >
                            {item.summary.length > 140 ? `${item.summary.slice(0, 140)}…` : item.summary}
                          </div>
                        )}
                      </div>
                    </div>
                    <DialogButton
                      style={{ ...COMPACT_BTN, padding: "8px 18px", flexShrink: 0 }}
                      onClick={() =>
                        showModal(
                          <BrowseDetailModal
                            item={item}
                            onInstallError={(msg) => setError(msg)}
                          />,
                        )
                      }
                    >
                      Details
                    </DialogButton>
                  </Focusable>
                );
              })}

              {hasMore && (
                <Field label="More mods available" bottomSeparator="none">
                  <DialogButton
                    style={{ ...COMPACT_BTN, padding: "8px 18px" }}
                    disabled={loadingMore}
                    onClick={() => void loadPage(source, sort, activeQuery, page + 1, true)}
                  >
                    {loadingMore ? "Loading…" : "Load more"}
                  </DialogButton>
                </Field>
              )}
            </>
          )}
        </DialogControlsSection>
      </Focusable>
    </div>
  );
}
