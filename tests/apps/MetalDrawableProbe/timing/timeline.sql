-- Bound at analysis time with SQL literals, never a layer wildcard. Surface
-- slice ends are GPU/post times. Only the actual DisplayFrame end is a present.
WITH surface AS (
    SELECT a.* FROM actual_frame_timeline_slice a JOIN process p USING (upid)
    WHERE p.pid = {pid} AND a.layer_name = {layer}
), sf AS (
    SELECT a.* FROM actual_frame_timeline_slice a JOIN process p USING (upid)
    WHERE p.pid = {sf_pid} AND coalesce(a.surface_frame_token, 0) = 0
      AND a.layer_name IS NULL
), marked AS (
    SELECT s.ts, s.dur, s.name FROM slice s JOIN thread_track tt ON tt.id = s.track_id
    JOIN thread t ON t.utid = tt.utid JOIN process p ON p.upid = t.upid
    WHERE p.pid = {pid} AND s.name GLOB {marker}
)
SELECT 'surface' AS kind, a.ts, a.dur, a.surface_frame_token AS token,
       a.display_frame_token AS display_token, a.present_type AS present,
       a.prediction_type AS prediction, a.jank_type AS jank,
       extract_arg(a.arg_set_id, 'Is Buffer?') AS detail,
       e.ts AS expected_ts, e.dur AS expected_dur
FROM surface a LEFT JOIN expected_frame_timeline_slice e
    ON e.upid = a.upid AND e.surface_frame_token = a.surface_frame_token
-- Expected SurfaceFrames are deduplicated by (upid, token), not by layer.
UNION ALL
SELECT 'display', a.ts, a.dur, 0, a.display_frame_token, a.present_type,
       a.prediction_type, a.jank_type, NULL, e.ts, e.dur
FROM sf a LEFT JOIN expected_frame_timeline_slice e ON e.upid = a.upid
    AND coalesce(e.surface_frame_token, 0) = 0 AND e.display_frame_token = a.display_frame_token
WHERE a.display_frame_token IN (SELECT display_frame_token FROM surface)
UNION ALL SELECT 'mark', ts, dur, 0, 0, NULL, NULL, NULL, name, NULL, NULL FROM marked
UNION ALL SELECT 'bounds', start_ts, end_ts-start_ts, 0, 0, NULL, NULL, NULL, NULL, NULL, NULL
    FROM trace_bounds
UNION ALL SELECT 'boot', ts, 0, 0, 0, NULL, NULL, NULL, clock_value, NULL, NULL
    FROM clock_snapshot WHERE clock_id = 6
UNION ALL SELECT 'clock_offset', b.ts, b.clock_value - m.clock_value, 0, 0, NULL, NULL, NULL,
       b.snapshot_id, NULL, NULL
    FROM clock_snapshot b JOIN clock_snapshot m
    ON b.snapshot_id = m.snapshot_id AND b.clock_id = 6 AND m.clock_id = 3
UNION ALL SELECT 'loss', 0, value, 0, 0, NULL, NULL, NULL, name, NULL, NULL FROM stats
    WHERE value > 0 AND (
        severity = 'data_loss'
        OR name IN (
            'config_write_into_file_no_flush',
            'frame_timeline_event_parser_errors',
            'frame_timeline_unpaired_end_event',
            'ftrace_bundle_tokenizer_errors',
            'ftrace_cpu_commit_overrun_delta',
            'ftrace_cpu_dropped_events_delta',
            'ftrace_cpu_overrun_delta',
            'traced_buf_bytes_overwritten',
            'traced_buf_chunks_discarded',
            'traced_buf_chunks_overwritten'
        )
    )
UNION ALL SELECT 'sf_unspecified_display', 0, count(*), 0, 0, NULL, NULL, NULL, NULL, NULL, NULL
    FROM sf WHERE display_frame_token > 0 AND dur > 0
      AND present_type = 'Unspecified Present'
      AND prediction_type = 'Valid Prediction';
