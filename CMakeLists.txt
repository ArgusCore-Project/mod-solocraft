# ArgusCore module — SoloCraft
# Scales a solo player's stats so they can complete group content alone.
#
# Requires: ArgusCore (TrinityCore Legion 7.3.5 fork)
# Build via:  cmake -DARGUS_EXTRA_MODULE_DIRS="<path_to_this_dir>" <ArgusCore_source>

include(AddModule)

add_argus_module(NAME "Solocraft")
