#pragma once

// GOTV demo recording per map, plus a generic uploader.
//
//  - Recording starts when a map goes live: `tv_enable 1`, then
//    `tv_record "<ru_demo_path><name>.dem"` where <name> comes from
//    ru_demo_name_format.
//  - At map end the stop waits for the GOTV flush (tv_delay + 15 s, see
//    match_end.cpp), then `tv_stoprecord`.
//  - The upload runs on its own thread: wait until the file size settles (or search
//    the demo dirs for this match's newest demo), then send the file as
//    application/octet-stream with ru_demo_upload_method (POST or PUT) to
//    ru_demo_upload_url, with the headers below, retrying network errors, 429 and 5xx
//    (ru_demo_upload_attempts).
//
// Upload headers (UploadHeaderLines), a later one replacing an earlier one of the same name:
//   1. the demo's metadata, which the Auto Tournament demo route reads (docs/PARITY.md §5):
//      Auto-Tournament-FileName / -MatchId / -MapNumber / -RoundNumber, and the same as Get5-*
//   2. ru_demo_upload_header entries
//   3. the ru_demo_upload_header_key / ru_demo_upload_header_value pair (the platform's token
//      header; get5_demo_upload_header_key / _value are aliases)
//
// Name / URL / header value tokens:
//   {TIME} (local, yyyy-mm-dd_HH-MM-SS)  {MATCH_ID}  {SLUG}  {MAP}  {MAP_NUMBER} (1-based)
//   {MAP_INDEX} (0-based)  {TEAM1}  {TEAM2}  {TEAM1_SCORE}  {TEAM2_SCORE}
//   upload only: {FILENAME}  {ROUND_NUMBER}
//
// Console / RCON settings:
//   ru_demo_recording_enabled 0|1          default 1
//   ru_demo_path <dir/>                    relative to the write path (csgo/readyup/ on a Ready Up
//                                          install, else csgo/), ends with '/', default "ReadyUp/"
//   ru_demo_name_format "<fmt>"            default "{TIME}_{MATCH_ID}_{MAP}_{TEAM1}_vs_{TEAM2}"
//   ru_demo_upload_url <url>|clear         empty = keep demos on disk only
//   ru_demo_upload_method POST|PUT         default POST
//   ru_demo_upload_header "<Name>" "<value>"   add/replace one header ("" value removes it)
//   ru_demo_upload_headers_clear
//   ru_demo_upload_header_key "<Name>"      the AT custom header's name ("" clears it)
//   ru_demo_upload_header_value "<value>"   its value ("" clears it); sent once both are set
//   ru_demo_upload_attempts <1-10>         default 3
//   ru_demo_status                         print settings, recording and the last upload
//
// Fleet mode (docs/FLEET.md §12.2): a demo of a platform-assigned match is streamed to the
// platform over the fleet link while it records (fleet.so tails the file; fleet_bridge.cpp
// installs the StreamHooks below). A streamed demo is never HTTP-uploaded. Everything else is
// unchanged: without a fleet link (or for local matches) demos are recorded, kept and uploaded
// exactly as above. fleet.so deletes a streamed file only after the platform confirmed it stored it
// in full, after fleet section demo_keep_hours. Separately, the retention sweep (retention.h) deletes any
// .dem in DemoDirs() last written more than config.json demo_keep_hours ago (default 24, 0 = keep),
// except the recording in progress (ActiveDemoFiles) and the loaded match's demos.
// Per match: match.assign rules.demo.record / rules.demo.upload (RecordingInfo::record / upload)
// win over ru_demo_recording_enabled and the upload / stream for that match.
// `tv_delay N` typed on the console is observed (not consumed) for the flush timing.

#include "readyup/status_snapshot.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace readyup::demo {

struct Settings {
  bool recordingEnabled = true;
  std::string path = "ReadyUp/";
  std::string nameFormat = "{TIME}_{MATCH_ID}_{MAP}_{TEAM1}_vs_{TEAM2}";
  std::string uploadUrl;
  std::string uploadMethod = "POST";
  std::vector<std::pair<std::string, std::string>> uploadHeaders;
  int uploadAttempts = 3;
  // The AT plugin's one custom header (ru_demo_upload_header_key / _value).
  std::string headerKey;
  std::string headerValue;
};

Settings Get();
void SetRecordingEnabled(bool on);
// Must not start with '/' or '.', must end with '/', no "//" or "..". Empty = csgo/ root.
bool SetPath(const std::string& path, std::string* err);
void SetNameFormat(const std::string& format);
void SetUploadUrl(const std::string& url);
bool SetUploadMethod(const std::string& method);
// Empty value removes the header.
void SetUploadHeader(const std::string& name, const std::string& value);
void ClearUploadHeaders();
void SetUploadAttempts(int attempts);
// Empty clears. A name with ':' or a line break, or a value with a line break, is refused.
bool SetUploadHeaderKey(const std::string& name);
bool SetUploadHeaderValue(const std::string& value);

// tv_delay seen on the console. Match cvars (tv_delay / tv_delay1) win.
void ObserveTvDelay(int seconds);
// max(tv_delay, tv_delay1) from the match cvars, else the value seen on the console,
// else CS2's default (10).
int TvDelaySeconds();

// ---------------------------------------------------------------------------- lifecycle

struct RecordingInfo {
  long long matchid = 0;
  std::string slug;
  int mapNumber = 1;  // 1-based
  std::string mapName;
  std::string team1;
  std::string team2;
  // The match's own rules.demo (fleet match.assign): -1 = the server's settings, 0 = off, 1 = on.
  // record: wins over ru_demo_recording_enabled. upload: 0 = no HTTP upload and no stream.
  int record = -1;
  int upload = -1;
};

// Streaming to the platform (FLEET.md §12.2), installed by fleet_bridge.cpp. Game thread.
//   begin(info, absPath, fileName): a recording started; true = fleet.so streams this file, so
//                                   it is not HTTP-uploaded (never called when info.upload == 0).
//   end(absPath):                   the GOTV flush is over and tv_stoprecord is queued.
struct StreamHooks {
  std::function<bool(const RecordingInfo& info, const std::string& absPath, const std::string& fileName)> begin;
  std::function<void(const std::string& absPath)> end;
};
void SetStreamHooks(StreamHooks hooks);
// The recording in progress is streamed to the platform.
bool CurrentRecordingStreamed();

// Pure (tested): whether a map's demo is HTTP-uploaded: a URL is set and the match did not turn
// uploads off (matchUpload: -1 = the server's settings, 0 = off, 1 = on).
bool UploadWanted(const Settings& s, int matchUpload);

// Game thread. Returns false when recording is disabled or commands could not be queued.
bool StartRecording(const RecordingInfo& info);
bool IsRecording();
// Retention (retention.h). Any thread. The dirs demos are recorded into: <write path>/<ru_demo_path>
// and csgo/<ru_demo_path> (absolute, no trailing '/'). The file names that must never be deleted:
// the recording in progress and the one waiting for its GOTV flush.
std::vector<std::string> DemoDirs();
std::vector<std::string> ActiveDemoFiles();
// Game thread. Stops after `delaySeconds` (the GOTV flush), then uploads when a URL is set.
// Returns false if nothing was recording.
bool StopAfterDelayAndUpload(double delaySeconds, int roundNumber, int team1Score, int team2Score);
// Game thread. Stops now, no upload (restart / admin end / match dropped): the partial demo is ended
// cleanly and handed to the stream (fleet) as it is. A map already waiting for its GOTV flush is
// finished and uploaded as planned.
void StopNowWithoutUpload();
// Game thread. A map started (RU_EVENT_MAP_START): GOTV's recording ended with the level change, so
// a recording still marked active is ended (tv_stoprecord, stopped event, stream end).
void OnMapStart();
// Also: StartRecording ends a stale recording (other match / map, or waiting for its flush) first,
// so a new map always gets its own file.

// ---------------------------------------------------------------------------- events

enum class DemoEventType { RecordingStarted, RecordingStopped, UploadStarted, UploadSucceeded, UploadFailed };

struct DemoEvent {
  DemoEventType type = DemoEventType::RecordingStarted;
  long long matchid = 0;
  int mapNumber = 1;        // 1-based
  std::string fileName;     // basename
  std::string path;         // relative to csgo/ (recording) or absolute (upload)
  double sizeMb = 0.0;      // upload events
  long httpStatus = 0;      // UploadSucceeded / UploadFailed
  std::string error;        // UploadFailed: "file_not_found", curl error or response excerpt
  int attempts = 0;
};

const char* EventTypeName(DemoEventType t);
std::string ToJson(const DemoEvent& e);

// Listeners run on the game thread (recording events) or the upload thread (upload events).
using Listener = std::function<void(const DemoEvent&)>;
void AddListener(Listener fn);

// ---------------------------------------------------------------------------- helpers

// Pure (tested). Replaces the tokens listed above; missing values stay empty.
struct TokenValues {
  std::string time;
  long long matchid = 0;
  std::string slug;
  std::string map;
  int mapNumber = 1;
  std::string team1;
  std::string team2;
  int team1Score = 0;
  int team2Score = 0;
  std::string fileName;
  int roundNumber = 0;
};
std::string ExpandTokens(const std::string& format, const TokenValues& v);
// Pure (tested): ExpandTokens + file-name safety (spaces -> '_', no path separators or quotes).
std::string FormatDemoFileName(const std::string& format, const TokenValues& v);

// Pure (tested): the upload's headers as "Name: value" lines (see the top of this file). The
// values of ru_demo_upload_header entries have their tokens expanded; names compare
// case-insensitively.
std::vector<std::string> UploadHeaderLines(const Settings& s, const TokenValues& v);

// Pure (tested): when the expected file is missing, the newest .dem whose name contains
// "_<matchid>_" (and the map name when given), not older than notBeforeEpoch.
struct DemoCandidate {
  std::string path;
  long long mtimeEpoch = 0;
};
std::string PickDemoForMatch(const std::vector<DemoCandidate>& files, const std::string& expectedFileName,
                             long long matchid, const std::string& mapName, long long notBeforeEpoch);

// Plugin reload (reload_state.cpp): settings, the recording in progress, a pending GOTV-flush
// stop (rescheduled with the time left) and uploads the unload interrupted (restarted).
status::Json SnapshotJson();
void RestoreJson(const status::Json& j);

// Settings commands above. Returns true if the line was consumed.
bool HandleConsoleLine(const std::vector<std::string>& args);
std::vector<std::string> StatusLines();

}  // namespace readyup::demo
