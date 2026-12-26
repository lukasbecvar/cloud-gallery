# Shared output helpers for build.sh, start.sh and clean.sh (POSIX sh, sourced).
# Inside the compiler container build.sh prints "@@cg:<kind> <text>" marker lines (CG_MARKERS=1);
# cg_stream turns them back into script messages, everything else is indented as tool output.
if [ -t 1 ] && [ -t 2 ] && [ -z "${NO_COLOR:-}" ] && [ -z "${CI:-}" ]; then
    CG_BOLD=$(printf '\033[1m') CG_DIM=$(printf '\033[2m') CG_RESET=$(printf '\033[0m')
    CG_RED=$(printf '\033[31m') CG_GREEN=$(printf '\033[32m') CG_YELLOW=$(printf '\033[33m') CG_BLUE=$(printf '\033[34m')
    CG_PIPE='  │ '
else
    CG_BOLD='' CG_DIM='' CG_RESET='' CG_RED='' CG_GREEN='' CG_YELLOW='' CG_BLUE=''
    CG_PIPE='  | '
fi
CG_GHA=${GITHUB_ACTIONS:-}
CG_START=$(date +%s)

cg_step() { printf '%s==>%s %s%s%s\n' "$CG_BLUE$CG_BOLD" "$CG_RESET" "$CG_BOLD" "$*" "$CG_RESET"; }
cg_ok() { printf '%s✓%s %s\n' "$CG_GREEN" "$CG_RESET" "$*"; }
cg_warn() { printf '%s! %s%s\n' "$CG_YELLOW" "$*" "$CG_RESET" >&2; }
cg_error() { printf '%s✗ %s%s\n' "$CG_RED" "$*" "$CG_RESET" >&2; }
cg_info() { printf '  %s\n' "$*"; }

cg_mark()
{
    _cg_kind=$1
    shift
    if [ -n "${CG_MARKERS:-}" ]; then
        printf '@@cg:%s %s\n' "$_cg_kind" "$*"
    else
        case $_cg_kind in
        step) cg_step "$@" ;;
        ok) cg_ok "$@" ;;
        *) cg_warn "$@" ;;
        esac
    fi
}

cg_indent()
{
    while IFS= read -r _cg_line || [ -n "$_cg_line" ]; do
        case $_cg_line in
        '@@cg:step '*) cg_step "${_cg_line#@@cg:step }" ;;
        '@@cg:ok '*) cg_ok "${_cg_line#@@cg:ok }" ;;
        '@@cg:warn '*) cg_warn "${_cg_line#@@cg:warn }" ;;
        *) printf '%s%s%s%s\n' "$CG_DIM" "$CG_PIPE" "$CG_RESET" "$_cg_line" ;;
        esac
    done
}

cg_stream()
{
    _cg_title=$1
    shift
    [ -z "$CG_GHA" ] || printf '::group::%s\n' "$_cg_title"
    _cg_status_file=$(mktemp)
    { "$@" 2>&1 && echo 0 >"$_cg_status_file" || echo $? >"$_cg_status_file"; } | cg_indent
    _cg_status=$(cat "$_cg_status_file")
    rm -f "$_cg_status_file"
    [ -z "$CG_GHA" ] || printf '::endgroup::\n'
    return "$_cg_status"
}

cg_elapsed()
{
    _cg_s=$(($(date +%s) - CG_START))
    if [ "$_cg_s" -ge 60 ]; then
        printf '%dm %02ds' $((_cg_s / 60)) $((_cg_s % 60))
    else
        printf '%ds' "$_cg_s"
    fi
}
