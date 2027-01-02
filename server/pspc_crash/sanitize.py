# SPDX-License-Identifier: GPL-2.0-or-later
"""Validation and sanitization for crash and bug reports.

Every incoming report is parsed strictly (no duplicate keys, no non-finite numbers) and
checked against the schema before anything is stored. All strings are normalized:
invalid surrogates and control/format characters are replaced, free text is limited in
length, and unknown top-level fields are rejected. Callers store the sanitized JSON
(or the original bytes when nothing needed changing).
"""

import json
import re

from .store import StoreError

CRASH_ID_RE = re.compile(r'^[A-Za-z0-9._-]{1,64}$')
PROCESS_RE = re.compile(r'^[A-Za-z0-9._-]{1,64}$')
TIME_UTC_RE = re.compile(r'^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$')
KINDS = ('signal', 'exception', 'fatal', 'java_exception', 'bug')
CRASH_REQUIRED_KEYS = ('schema', 'crash_id', 'kind', 'process', 'time_utc', 'build', 'crash')
ALLOWED_TOP_KEYS = frozenset((
    'schema', 'crash_id', 'kind', 'process', 'time_utc', 'build', 'environment', 'runtime',
    'game', 'upload', 'crash', 'stack', 'guest', 'modules', 'log_tail', 'bug',
))
MAX_DEPTH = 16
MAX_NODES = 50000
MAX_KEY_LENGTH = 128
DEFAULT_STRING_LIMIT = 4096
MAX_BUG_DESCRIPTION = 8192
MAX_CRASH_MESSAGE = 4096
MAX_LOG_LINE = 2048
MAX_STACK_FRAMES = 512
MAX_MODULES = 256
MAX_LOG_LINES = 512
MAX_REGISTERS = 64

# Smart punctuation and bidi/zero-width formatting characters are replaced so report
# text cannot spoof terminal/admin output.
_REPLACED_CODEPOINTS = frozenset((0x200B, 0x200C, 0x200D, 0x200E, 0x200F,
                                  0x202A, 0x202B, 0x202C, 0x202D, 0x202E,
                                  0x2066, 0x2067, 0x2068, 0x2069))


def _reject_constant(name):
    raise StoreError(400, 'bad_json', 'Non-finite numbers are not allowed.')


def _no_duplicate_pairs(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise StoreError(400, 'bad_json', 'Duplicate JSON keys are not allowed.')
        obj[key] = value
    return obj


def parse_json_body(raw):
    """Decode and parse a report body without duplicate keys or non-finite numbers."""
    try:
        text = raw.decode('utf-8')
    except UnicodeDecodeError:
        raise StoreError(400, 'bad_json', 'The request body is not UTF-8.')
    try:
        return json.loads(text, object_pairs_hook=_no_duplicate_pairs, parse_constant=_reject_constant)
    except StoreError:
        raise
    except (ValueError, RecursionError):
        raise StoreError(400, 'bad_json', 'The request body is not valid JSON.')


def _is_control(cp):
    return cp < 0x20 or cp == 0x7F or 0x80 <= cp <= 0x9F


def sanitize_string(value, limit=DEFAULT_STRING_LIMIT, allow_newlines=False):
    """Return a bounded string with controls/surrogates/format characters replaced."""
    out = []
    for ch in value:
        cp = ord(ch)
        if 0xD800 <= cp <= 0xDFFF:
            out.append('?')
        elif cp < 0x20 or cp == 0x7F or 0x80 <= cp <= 0x9F:
            if allow_newlines and ch in ('\n', '\t'):
                out.append(ch)
            else:
                out.append(' ')
        elif cp in _REPLACED_CODEPOINTS:
            out.append('?')
        else:
            out.append(ch)
        if len(out) >= limit:
            break
    return ''.join(out)


def _safe_field_name(name):
    return name if re.fullmatch(r'[A-Za-z0-9_]{1,40}', name) else 'unknown'


def _sanitize_value(value, *, depth, counter, limit, allow_newlines, key=''):
    """Recursively sanitize a JSON value with depth, node-count and length bounds."""
    if depth > MAX_DEPTH:
        raise StoreError(400, 'too_deep', 'Report nesting is too deep.')
    counter[0] += 1
    if counter[0] > MAX_NODES:
        raise StoreError(400, 'too_large', 'Report has too many values.')
    if value is None or isinstance(value, bool):
        return value
    if isinstance(value, int):
        # Keep ids/counters sane; disallow absurd numbers.
        if not (-(1 << 63) <= value <= (1 << 63) - 1):
            raise StoreError(400, 'bad_number', 'Number out of range.')
        return value
    if isinstance(value, float):
        if value != value or value in (float('inf'), float('-inf')):
            raise StoreError(400, 'bad_number', 'Non-finite numbers are not allowed.')
        return value
    if isinstance(value, str):
        return sanitize_string(value, limit, allow_newlines)
    if isinstance(value, list):
        if len(value) > MAX_NODES:
            raise StoreError(400, 'too_large', 'Report list is too long.')
        return [_sanitize_value(item, depth=depth + 1, counter=counter, limit=limit,
                                allow_newlines=allow_newlines, key=key) for item in value]
    if isinstance(value, dict):
        if len(value) > MAX_NODES:
            raise StoreError(400, 'too_large', 'Report object is too large.')
        out = {}
        for k, item in value.items():
            if not isinstance(k, str):
                raise StoreError(400, 'bad_json', 'Object keys must be strings.')
            clean_key = sanitize_string(k, MAX_KEY_LENGTH, False)
            if not clean_key:
                raise StoreError(400, 'bad_json', 'Empty object key.')
            if clean_key in out:
                raise StoreError(400, 'bad_json', 'Duplicate JSON keys are not allowed.')
            out[clean_key] = _sanitize_value(item, depth=depth + 1, counter=counter, limit=limit,
                                             allow_newlines=allow_newlines, key=clean_key)
        return out
    raise StoreError(400, 'bad_json', 'Unsupported JSON value.')


def _require_text(value, code, message, limit=DEFAULT_STRING_LIMIT):
    if not isinstance(value, str):
        raise StoreError(400, code, message)
    return sanitize_string(value, limit, False)


def _validate_build(data):
    build = data.get('build')
    if not isinstance(build, dict):
        raise StoreError(400, 'bad_field', 'Field build must be an object.')
    counter = [0]
    clean = _sanitize_value(build, depth=1, counter=counter, limit=256, allow_newlines=False)
    if len(clean) > 64:
        raise StoreError(400, 'bad_field', 'Field build has too many entries.')
    return clean


def _validate_crash(value, is_bug):
    if is_bug:
        if value is not None:
            raise StoreError(400, 'bad_field', 'Bug reports must not include crash details.')
        return None
    if not isinstance(value, dict):
        raise StoreError(400, 'bad_field', 'Field crash must be an object.')
    if len(value) > 64:
        raise StoreError(400, 'bad_field', 'Field crash has too many entries.')
    counter = [0]
    out = {}
    for key, item in value.items():
        if key == 'message':
            if item is not None and not isinstance(item, str):
                raise StoreError(400, 'bad_field', 'Field crash.message must be a string or null.')
            out[key] = None if item is None else sanitize_string(item, MAX_CRASH_MESSAGE, True)
        elif key in ('signal', 'exception_code', 'fault_address'):
            if item is not None and not isinstance(item, str):
                raise StoreError(400, 'bad_field', 'Field crash.%s must be a string or null.' % key)
            out[key] = None if item is None else sanitize_string(item, 64, False)
        elif key in ('signal_number', 'thread_id', 'line'):
            if item is not None and (type(item) is not int or not (-(1 << 63) <= item <= (1 << 63) - 1)):
                raise StoreError(400, 'bad_field', 'Field crash.%s must be an integer or null.' % key)
            out[key] = item
        elif key == 'fault_in_guest_memory':
            if not isinstance(item, bool):
                raise StoreError(400, 'bad_field', 'Field crash.fault_in_guest_memory must be a boolean.')
            out[key] = item
        elif key == 'registers':
            if not isinstance(item, dict):
                raise StoreError(400, 'bad_field', 'Field crash.registers must be an object.')
            if len(item) > MAX_REGISTERS:
                raise StoreError(400, 'bad_field', 'Field crash.registers has too many entries.')
            regs = {}
            for name, reg in item.items():
                if not isinstance(reg, str):
                    raise StoreError(400, 'bad_field', 'Register values must be strings.')
                clean_name = sanitize_string(str(name), 32, False)
                if not clean_name or not re.fullmatch(r'[A-Za-z0-9._-]{1,32}', clean_name):
                    raise StoreError(400, 'bad_field', 'Invalid register name.')
                regs[clean_name] = sanitize_string(reg, 64, False)
            out['registers'] = regs
        else:
            out[sanitize_string(str(key), MAX_KEY_LENGTH, False)] = _sanitize_value(
                item, depth=2, counter=counter, limit=256, allow_newlines=False)
    return out


def _validate_bug(value):
    if not isinstance(value, dict):
        raise StoreError(400, 'bad_field', 'Field bug must be an object.')
    unknown = sorted(k for k in value if k != 'description')
    if unknown:
        raise StoreError(400, 'unknown_field', 'Unknown field in bug: %s.' % _safe_field_name(unknown[0]))
    if 'description' not in value:
        raise StoreError(400, 'missing_field', 'Missing required field: bug.description.')
    description = value.get('description')
    if not isinstance(description, str):
        raise StoreError(400, 'bad_field', 'Field bug.description must be a string.')
    description = description.replace('\r\n', '\n').replace('\r', '\n')
    clean = sanitize_string(description, MAX_BUG_DESCRIPTION, True).strip()
    if not clean:
        raise StoreError(400, 'empty_description', 'Bug description must not be empty.')
    return {'description': clean}


def _validate_stack(value, is_bug):
    if value is None:
        return None
    if not isinstance(value, list):
        raise StoreError(400, 'bad_field', 'Field stack must be an array.')
    if is_bug:
        if value:
            raise StoreError(400, 'bad_field', 'Bug reports must not include a call stack.')
        return []
    if len(value) > MAX_STACK_FRAMES:
        raise StoreError(400, 'bad_field', 'Field stack has too many frames.')
    counter = [0]
    frames = []
    for index, frame in enumerate(value):
        if not isinstance(frame, dict):
            raise StoreError(400, 'bad_field', 'Each stack frame must be an object.')
        if len(frame) > 32:
            raise StoreError(400, 'bad_field', 'A stack frame has too many entries.')
        clean = _sanitize_value(frame, depth=2, counter=counter, limit=512, allow_newlines=False)
        clean['frame'] = index
        frames.append(clean)
    return frames


def _validate_modules(value):
    if value is None:
        return None
    if not isinstance(value, list):
        raise StoreError(400, 'bad_field', 'Field modules must be an array.')
    if len(value) > MAX_MODULES:
        raise StoreError(400, 'bad_field', 'Field modules has too many entries.')
    counter = [0]
    modules = []
    for entry in value:
        if not isinstance(entry, dict):
            raise StoreError(400, 'bad_field', 'Each module must be an object.')
        if len(entry) > 32:
            raise StoreError(400, 'bad_field', 'A module has too many entries.')
        modules.append(_sanitize_value(entry, depth=2, counter=counter, limit=256, allow_newlines=False))
    return modules


def _validate_log_tail(value):
    if value is None:
        return None
    if not isinstance(value, dict):
        raise StoreError(400, 'bad_field', 'Field log_tail must be an object.')
    out = {}
    for key, item in value.items():
        if key == 'lines':
            if not isinstance(item, list):
                raise StoreError(400, 'bad_field', 'Field log_tail.lines must be an array.')
            if len(item) > MAX_LOG_LINES:
                raise StoreError(400, 'bad_field', 'Field log_tail.lines has too many lines.')
            lines = []
            for line in item:
                if not isinstance(line, str):
                    raise StoreError(400, 'bad_field', 'Log lines must be strings.')
                lines.append(sanitize_string(line, MAX_LOG_LINE, True))
            out['lines'] = lines
        elif key == 'truncated':
            if not isinstance(item, bool):
                raise StoreError(400, 'bad_field', 'Field log_tail.truncated must be a boolean.')
            out['truncated'] = item
        else:
            out[sanitize_string(str(key), MAX_KEY_LENGTH, False)] = _sanitize_value(
                item, depth=2, counter=[0], limit=256, allow_newlines=False)
    return out


def validate_report(data):
    """Validate `data` and return a sanitized copy. Raises StoreError(400, ...)."""
    if not isinstance(data, dict):
        raise StoreError(400, 'bad_json', 'The report must be a JSON object.')
    unknown = sorted(k for k in data if k not in ALLOWED_TOP_KEYS)
    if unknown:
        raise StoreError(400, 'unknown_field', 'Unknown field: %s.' % _safe_field_name(unknown[0]))

    schema = data.get('schema')
    if type(schema) is not int or schema != 1:
        raise StoreError(400, 'bad_schema', 'Unsupported report schema.')

    crash_id = data.get('crash_id')
    if not isinstance(crash_id, str) or not CRASH_ID_RE.fullmatch(crash_id):
        raise StoreError(400, 'bad_crash_id', 'Invalid crash_id.')

    kind = data.get('kind')
    if not isinstance(kind, str) or kind not in KINDS:
        raise StoreError(400, 'bad_kind', 'Unsupported report kind.')

    is_bug = kind == 'bug'
    required = CRASH_REQUIRED_KEYS if not is_bug else tuple(
        key for key in CRASH_REQUIRED_KEYS if key != 'crash') + ('bug',)
    for key in required:
        if key not in data:
            raise StoreError(400, 'missing_field', 'Missing required field: %s.' % key)
    if is_bug and 'stack' in data:
        _validate_stack(data.get('stack'), True)
    if not is_bug and 'bug' in data:
        raise StoreError(400, 'bad_field', 'Field bug is only valid for bug reports.')

    process = data.get('process')
    if not isinstance(process, str) or not PROCESS_RE.fullmatch(process):
        raise StoreError(400, 'bad_field', 'Invalid process name.')
    time_utc = data.get('time_utc')
    if not isinstance(time_utc, str) or not TIME_UTC_RE.fullmatch(time_utc):
        raise StoreError(400, 'bad_field', 'Invalid time_utc value.')

    clean = {
        'schema': 1,
        'crash_id': crash_id,
        'kind': kind,
        'process': process,
        'time_utc': time_utc,
        'build': _validate_build(data),
    }
    for section in ('environment', 'runtime', 'game', 'upload', 'guest'):
        value = data.get(section)
        if value is None:
            continue
        if not isinstance(value, dict):
            raise StoreError(400, 'bad_field', 'Field %s must be an object.' % section)
        clean[section] = _sanitize_value(value, depth=1, counter=[0], limit=512, allow_newlines=False)

    if 'crash' in data or not is_bug:
        clean['crash'] = _validate_crash(data.get('crash'), is_bug)
    if is_bug:
        clean['bug'] = _validate_bug(data.get('bug'))
    if 'stack' in data:
        clean['stack'] = _validate_stack(data.get('stack'), is_bug)
    if 'modules' in data:
        modules = _validate_modules(data.get('modules'))
        if modules is not None:
            clean['modules'] = modules
    if 'log_tail' in data:
        log_tail = _validate_log_tail(data.get('log_tail'))
        if log_tail is not None:
            clean['log_tail'] = log_tail
    return clean


def sanitize_report(raw):
    """Parse, validate and sanitize `raw` bytes.

    Returns (clean_dict, bytes_to_store). When the input needed no sanitization the
    original bytes are preserved; otherwise the sanitized report is serialized.
    """
    parsed = parse_json_body(raw)
    clean = validate_report(parsed)
    if clean == parsed:
        return clean, bytes(raw)
    return clean, json.dumps(clean, ensure_ascii=True, separators=(',', ':')).encode('utf-8')
