# Default local co-occurrence scope for the three-argument SQL reader.
# The radius counts logical positions on each side, including runs.
# A 64 KiB span of uncompressed 4D vertices on either side is 2048 positions.
set(LP_COOCC_MAX_TIER 4)
set(LP_COOCC_RADIUS 2048)
# Number of distinct local trajectories to open, independent of page size.
# The explicit tier/radius overload remains exhaustive within that scope.
set(LP_COOCC_PATHS 2048)
