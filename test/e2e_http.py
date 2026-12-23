"""End-to-end test of the HTTP transport against test/hardware firmware.

Usage:
  python3 test/e2e_http.py http://<board-ip>/api

Runs the conformance vectors, then HTTP-specific checks. Standard library
only. Prints "E2E pass=<n> fail=<n>".
"""
import http.client
import json
import os
import socket
import statistics
import sys
import threading
import time
import urllib.error
import urllib.parse

import conformance
from conformance import ABSENT, Http


def main():
    base = sys.argv[1].rstrip('/')
    h = Http(base)
    results = []

    def check(name, cond, detail=''):
        results.append(bool(cond))
        print(('PASS ' if cond else 'FAIL ') + name + ('' if cond else ': ' + str(detail)), flush=True)

    def raw(method, path, query=None, body=ABSENT, headers=None, client=None):
        # A dead or unreachable board must fail this check, not abort the
        # run (conformance.run already guards its vectors the same way).
        # URLError is an OSError, as are socket.timeout/TimeoutError. The
        # sentinel lets the existing checks reject it: got=None
        # short-circuits every `got == ... and json.loads(data)` guard, and
        # data carries the error for the check's detail.
        try:
            return (client or h).raw(method, path, query, body, headers)
        except (OSError, urllib.error.URLError) as e:
            return None, repr(e).encode(), {}, 0.0

    def call(op, path, query, body, client=None):
        try:
            return (client or h).call(op, path, query, body)
        except (OSError, urllib.error.URLError):
            return 'error', None

    conformance.run(h, 'http', check)

    # Status codes.
    for path, method, body, query, code in [
        ('/nope', 'GET', ABSENT, None, 404),
        ('/lamp/brightness', 'PUT', 999, None, 422),
        ('/sensors/serial', 'PUT', 1, None, 405),
        ('/lamp', 'GET', ABSENT, {'depth': 'abc'}, 400),
        ('/lamp', 'GET', ABSENT, {'view': 'tree'}, 400),
        ('/lamp', 'POST', b'{"on":', None, 400),
    ]:
        got, data, _, _ = raw(method, path, query, body)
        check(f'status {method} {path} {query or ""} -> {code}', got == code, (got, data[:120]))

    # PUT and PATCH map to set like POST.
    got, data, _, _ = raw('PATCH', '/lamp', None, {'brightness': 9})
    check('PATCH patches', got == 200 and json.loads(data) == {'brightness': 9}, data)
    got, data, _, _ = raw('PUT', '/lamp/brightness', None, 128)
    check('PUT sets', got == 200 and json.loads(data) == 128, data)

    # A shape in a GET body (curl/clients) and in ?shape= (browsers).
    got, data, _, _ = raw('GET', '/', None, {'lamp': {'brightness': None}})
    check('GET body shape', got == 200 and json.loads(data) == {'lamp': {'brightness': 128}}, data)
    got, data, _, _ = raw('GET', '/', {'shape': '{"lamp":{"on":1}}'})
    check('invalid shape value', got == 400, data)
    got, data, _, _ = raw('GET', '/', {'shape': '{"lamp":true}'}, {'lamp': True})
    check('shape given twice', got == 400, data)

    # Small responses carry Content-Length; large ones are chunked.
    got, data, headers, _ = raw('GET', '/lamp')
    check('small response has Content-Length', 'Content-Length' in headers and
          'chunked' not in headers.get('Transfer-Encoding', ''), headers)
    got, data, headers, _ = raw('GET', '/', {'view': 'schema'})
    try:
        schema = json.loads(data) if got == 200 else {}
    except ValueError:
        schema = {}
    check('large response is chunked', got == 200 and len(data) > 512 and
          headers.get('Transfer-Encoding') == 'chunked', (len(data), headers))
    check('large response parses', got == 200 and
          schema.get('children', {}).get('net', {}).get('children', {}).get('remote') ==
          {'type': 'action', 'arg': 'any', 'deferred': True}, schema)

    # Outside the API prefix.
    got, data, _, _ = raw('GET', '/', client=Http(base + 'x'))
    check('prefix boundary (/apix)', got == 404, (got, data[:80]))

    # Body limit (Config::maxRequestBody = 4096).
    got, data, _, _ = raw('POST', '/lamp/label', None, b'"' + b'x' * 5000 + b'"')
    check('body too large -> 413', got == 413, (got, data[:80]))

    # CORS (enabled in the test firmware).
    got, data, headers, _ = raw('OPTIONS', '/lamp')
    check('CORS preflight', got == 204 and headers.get('Access-Control-Allow-Origin') == '*', (got, headers))
    got, data, headers, _ = raw('GET', '/lamp')
    check('CORS header on responses', headers.get('Access-Control-Allow-Origin') == '*', headers)

    # Access control: writes under /secure need the bearer token.
    got, data, _, _ = raw('PUT', '/secure/secret', None, 5)
    check('write without token -> 403', got == 403 and json.loads(data)['error'] == 'unauthorized', (got, data))
    got, data, _, _ = raw('PUT', '/secure/secret', None, 5, {'Authorization': 'Bearer wrong'})
    check('wrong token -> 403', got == 403, got)
    got, data, _, _ = raw('PUT', '/secure/secret', None, 5, {'Authorization': 'Bearer test-token'})
    check('bearer token -> 200', got == 200 and json.loads(data) == 5, (got, data))
    got, data, _, _ = raw('PUT', '/secure/secret', {'token': 'test-token'}, 6)
    check('?token= -> 200', got == 200, got)
    got, data, _, _ = raw('POST', '/', None, {'lamp': {'on': True}, 'secure': {'secret': 1}})
    check('patch touching /secure -> 403, nothing applied', got == 403 and
          call('get', '/lamp/on', {}, ABSENT) == ('ok', False), (got, data))
    check('reads stay open', call('get', '/secure/secret', {}, ABSENT) == ('ok', 6))

    # File nodes: raw bytes both ways, past maxRequestBody.
    blob = os.urandom(20000)
    got, data, _, ms = raw('PUT', '/files/blob', None, blob, {'Content-Type': 'application/octet-stream'})
    check(f'file upload ({ms:.0f} ms)', got == 200 and json.loads(data) == {'bytes': 20000}, (got, data[:80]))
    got, data, headers, ms = raw('GET', '/files/blob')
    check(f'file download ({ms:.0f} ms)', got == 200 and data == blob and headers.get('Content-Length') == '20000' and
          headers.get('Content-Type') == 'application/octet-stream' and
          'filename="blob.bin"' in headers.get('Content-Disposition', ''), (got, len(data), headers))
    for i in range(3):  # the body is drained, so the client always reads the 413
        got, data, _, _ = raw('PUT', '/files/blob', None, os.urandom(40000))
        check(f'file too large -> 413 ({i + 1}/3)', got == 413, (got, data[:80]))
    # Scenario (card http-refusal-lingering-close): a 300 KB PUT to
    # /files/blob (maxSize 32768) is refused at open, over kDrainLimit
    # (256 KB, http_internal.h:70), so serve() (http_server.cpp) does not
    # read the body. Before the fix the socket closed with unread data in
    # it: lwIP answered RST and the client, which sends the whole body
    # before reading, saw IncompleteRead or a reset instead of the 413.
    # Now: the refusal carries Connection: close, the server half-closes
    # and drops the body for a bounded time (500 ms) before httpd closes,
    # and ESP_FAIL keeps httpd from purging the rest. The body is sent in
    # two steps so the second client's GET really lands during the upload:
    # it must be answered within a second - the bounded close does not hold
    # the httpd task.
    su = urllib.parse.urlsplit(base)
    big = os.urandom(300 * 1024)  # over kDrainLimit
    put = http.client.HTTPConnection(su.hostname, su.port or 80, timeout=20)
    seen = []

    def second_client():
        c = http.client.HTTPConnection(su.hostname, su.port or 80, timeout=10)
        t0 = time.monotonic()
        try:
            c.request('GET', su.path + '/lamp')
            r = c.getresponse()
            r.read()
            seen.append(('ok', r.status, time.monotonic() - t0))
        except OSError as e:
            seen.append(('error', repr(e), time.monotonic() - t0))
        finally:
            c.close()

    send_err = None
    try:
        put.putrequest('PUT', su.path + '/files/blob')
        put.putheader('Content-Type', 'application/octet-stream')
        put.putheader('Content-Length', str(len(big)))
        put.endheaders()
    except OSError as e:
        # endheaders() connects: a dead board fails here, before send().
        send_err = repr(e)
    th = threading.Thread(target=second_client)
    th.start()
    try:
        put.send(big)
    except OSError as e:
        # The bounded close releases the connection while the client is still
        # sending it: this bench's link pushes ~155 KB/s, so 300 KB takes
        # ~2 s and the bound is 500 ms - and the short bound is the point:
        # the httpd task serves everyone else (the check below). What the
        # card is about is that the reply is not lost in the close: it went
        # out before the server closed, so http.client reads it below even
        # when the send side saw the close (a reset before the fix could
        # take the reply with it).
        send_err = repr(e)
    outcome = None
    try:
        if put.sock is None:  # endheaders()/send() never connected
            raise ConnectionError('no connection')
        r = put.getresponse()
        body = r.read()
        hdrs = dict((k.lower(), v) for k, v in r.getheaders())
        outcome = ('reply', r.status, hdrs, body)
    except (OSError, http.client.HTTPException) as e:
        # Before the fix the close with unread data sent RST: the client saw
        # IncompleteRead here (the 413's body lost in it), or a reset on the
        # send above and no reply at all.
        outcome = ('error', repr(e) + ' (send: ' + str(send_err) + ')', None, None)
    finally:
        put.close()
    th.join()
    err = None
    if outcome[0] == 'reply' and outcome[1] == 413:
        try:
            err = json.loads(outcome[3])['error']
        except (ValueError, KeyError):
            err = None
    check('over-limit PUT -> 413 body read by http.client', err == 'too_large', outcome)
    check('over-limit refusal says Connection: close',
          outcome[0] == 'reply' and outcome[2].get('connection') == 'close', outcome[2])
    check('second client answered within 1 s during the upload',
          seen and seen[0][0] == 'ok' and seen[0][1] == 200 and seen[0][2] < 1.0, seen)
    # Scenario (card file-refusal-midbody-coverage): a file node whose sink
    # refuses mid-upload, so receiveFile's over-limit write-failure branch
    # (http_files.cpp:20-31) is reached on a board - the open refusal above
    # covers serve()'s site, not this one. /files/refusal's maxSize is 0, so
    # the open passes (file.cpp:199 checks the announced size only when
    # maxSize is nonzero) and the whole body streams; the sink takes the
    # first chunk (~1 KB) and then fails the write with ~305 KB left, over
    # kDrainLimit (256 KB, http_internal.h:71). Before the fix the handler
    # returned ESP_FAIL with the body unread: lwIP answered RST and
    # http.client, which sends the whole body before reading, saw
    # IncompleteRead instead of the 413. Now the error went out with the
    # write (writeError runs without the API lock) and the handler
    # half-closes and drops the body for a bounded time (lingeringClose),
    # so the 413 body is read here, the connection ends after it, and the
    # bound keeps httpd free for the second client.
    put = http.client.HTTPConnection(su.hostname, su.port or 80, timeout=20)
    big = os.urandom(300 * 1024)  # over kDrainLimit
    seen2 = []

    def second_client2():
        c = http.client.HTTPConnection(su.hostname, su.port or 80, timeout=10)
        t0 = time.monotonic()
        try:
            c.request('GET', su.path + '/lamp')
            r = c.getresponse()
            r.read()
            seen2.append(('ok', r.status, time.monotonic() - t0))
        except OSError as e:
            seen2.append(('error', repr(e), time.monotonic() - t0))
        finally:
            c.close()

    th2 = threading.Thread(target=second_client2)
    th2.start()
    send_err = None
    try:
        put.putrequest('PUT', su.path + '/files/refusal')
        put.putheader('Content-Type', 'application/octet-stream')
        put.putheader('Content-Length', str(len(big)))
        put.endheaders()
        put.send(big)
    except OSError as e:
        # As in the open refusal above: the bounded close releases the
        # connection while the client is still sending it. What matters is
        # that the 413 went out before the close, so http.client reads it
        # below even when the send side saw the close.
        send_err = repr(e)
    outcome = None
    closed = None
    try:
        if put.sock is None:  # putrequest()/send() never connected
            raise ConnectionError('no connection')
        r = put.getresponse()
        body = r.read()
        outcome = ('reply', r.status, body)
        # The graceful close, observed: the connection ends for the client -
        # a follow-up on it fails (reset or EOF), it is not answered and it
        # does not hang. The half-close is what kept the body above alive;
        # the reset before the fix lost it (the IncompleteRead below is its
        # signature).
        if put.sock is None:
            closed = 'closed: http.client dropped the connection'
        else:
            try:
                put.sock.settimeout(3)
                put.request('GET', su.path + '/lamp')
                put.getresponse().read()
                closed = 'answered: the connection was still open'
            except TimeoutError:
                closed = 'hung'
            except (OSError, http.client.HTTPException) as e:
                closed = 'closed: ' + repr(e)
    except (OSError, http.client.HTTPException) as e:
        # Before the fix the close with the body unread sent RST: the
        # client saw IncompleteRead here (the 413's body lost in it), or a
        # reset on the send above and no reply at all.
        outcome = ('error', repr(e) + ' (send: ' + str(send_err) + ')')
    finally:
        put.close()
    th2.join()
    err = None
    if outcome[0] == 'reply' and outcome[1] == 413:
        try:
            err = json.loads(outcome[2])['error']
        except (ValueError, KeyError):
            err = None
    check('mid-body refusal over the drain limit -> 413 body read by http.client',
          err == 'too_large', outcome)
    check('mid-body refusal closes the connection after the body',
          isinstance(closed, str) and closed.startswith('closed:'), closed)
    check('second client answered within 1 s during the mid-body upload',
          seen2 and seen2[0][0] == 'ok' and seen2[0][1] == 200 and seen2[0][2] < 1.0, seen2)
    got, data, _, _ = raw('GET', '/files/blob', {'view': 'schema'})
    check('file schema', got == 200 and json.loads(data) == {
        'type': 'file', 'readable': True, 'writable': True, 'maxSize': 32768,
        'contentType': 'application/octet-stream', 'accept': '.bin'}, data)
    r = call('get', '/files', {}, ABSENT)
    # Only the directory listing: blob, backup, upload and file are file nodes.
    check('file left out of values', r[0] == 'ok' and list(r[1]) == ['entries'], r)
    # A directory listing: file nodes in a read-only keyed list's elements,
    # uploads named by ?filename=. Idempotent: the directory lives in RAM.
    got, data, _, _ = raw('PUT', '/files/entries/notes.txt/content', None, b'edited')
    check('element file upload', got == 200 and json.loads(data) == 'notes.txt', (got, data))
    got, data, headers, _ = raw('GET', '/files/entries/notes.txt/content')
    check('element file download', got == 200 and data == b'edited' and
          headers.get('Content-Disposition') == 'attachment; filename="notes.txt"', (got, data, headers))
    name = 'r\u00e9 "x".txt'
    got, data, _, _ = raw('PUT', '/files/upload', {'filename': name}, b'new bytes')
    check('upload with ?filename=', got == 200 and json.loads(data) == name, (got, data))
    got, data, headers, _ = raw('GET', '/files/entries/' + urllib.parse.quote(name) + '/content')
    check('download of a non-ASCII name', got == 200 and data == b'new bytes' and
          headers.get('Content-Disposition') ==
          'attachment; filename="r__ _x_.txt"; filename*=UTF-8\'\'r%C3%A9%20%22x%22.txt', (got, data, headers))
    got, data, headers, _ = raw('GET', '/files/file', {'filename': name})
    check('download with ?filename=', got == 200 and data == b'new bytes' and
          'filename*=UTF-8\'\'r%C3%A9%20%22x%22.txt' in headers.get('Content-Disposition', ''), (got, data, headers))
    got, data, _, _ = raw('GET', '/files/file')
    check('download without a name -> 422', got == 422 and b'the file has no name' in data, (got, data))
    got, data, _, _ = raw('PUT', '/files/upload', None, b'x')
    check('upload without a name -> 422', got == 422 and b'bad file name' in data, (got, data))
    r = call('get', '/files/entries', {}, ABSENT)
    check('listing updated', r[0] == 'ok' and {'name': name, 'size': 9} in r[1], r)
    # Chunked refusal (card http-chunked-hil; fix 0528fb5 here, 1c4673e on
    # http-chunked-reject). esp_http_server (IDF 6.1) decodes chunked only on
    # the response path: a chunked request read as content_len = 0, so a
    # chunked upload to a file node finished as a 0-byte file, and the unread
    # chunk bytes poisoned the next request's parse on that connection.
    # serve() refuses a Transfer-Encoding it does not decode with
    # 501 Not Implemented before the file-node path, and closes the
    # connection (DESIGN.md section 10.2). A raw socket: http.client cannot
    # send a chunked request body.
    srv = urllib.parse.urlsplit(base)
    name = 'chunked-hil.txt'
    # A dead board: leave reply empty so the checks below fail, not crash.
    chunks, closed = [], False
    try:
        s = socket.create_connection((srv.hostname, srv.port or 80), timeout=5)
        s.sendall(b'POST ' + (srv.path + '/files/upload?filename=' + name).encode() +
                  b' HTTP/1.1\r\nHost: ' + srv.hostname.encode() +
                  b'\r\nTransfer-Encoding: chunked\r\n\r\n' +
                  b'5\r\nhello\r\n0\r\n\r\n')
        try:
            while True:
                piece = s.recv(4096)
                if not piece:
                    closed = True  # the refusal closes: nothing is left to poison
                    break
                chunks.append(piece)
        except socket.timeout:
            pass
        s.close()
    except OSError:
        pass
    reply = b''.join(chunks)
    head, _, body = reply.partition(b'\r\n\r\n')
    status = head.split(b'\r\n')[0].decode(errors='replace')
    check('chunked POST -> 501 Not Implemented', status == 'HTTP/1.1 501 Not Implemented', (status, head[:80]))
    try:
        err = json.loads(body)
    except ValueError:
        err = {}
    check('chunked refusal body is a JSON error',
          err.get('error') == 'bad_request' and
          err.get('message') == 'the body must not be transfer-encoded', body[:120])
    got, data, _, _ = raw('GET', '/files/entries/' + name + '/content')
    r = call('get', '/files/entries', {}, ABSENT)
    listed = r[0] == 'ok' and any(e.get('name') == name for e in r[1])
    check('chunked upload created no file',
          got == 404 and json.loads(data).get('error') == 'not_found' and not listed,
          (got, data[:120], r))
    check('the refusal closed the connection', closed, reply[:80])
    got, data, _, _ = raw('GET', '/lamp')
    try:
        parsed = json.loads(data)
    except ValueError:
        parsed = None
    check('a reconnected request parses cleanly', got == 200 and parsed is not None, (got, data[:80]))
    # The backup: the persisted state, Admin-only, restored leniently.
    auth = {'Authorization': 'Bearer test-token'}
    got, data, _, _ = raw('GET', '/files/backup')
    check('backup needs the token', got == 403, got)
    # Only values that differ from their defaults are in it (DESIGN.md §12).
    name = call('get', '/settings/name', {}, ABSENT)[1]
    call('set', '/settings/name', {}, 'in-backup')
    got, data, headers, _ = raw('GET', '/files/backup', None, ABSENT, auth)
    backup = json.loads(data) if got == 200 else {}
    check('backup download', got == 200 and backup.get('settings', {}).get('name') == 'in-backup' and
          headers.get('Content-Type') == 'application/json', (got, data[:120]))
    got, data, _, _ = raw('PUT', '/files/backup', None,
                            json.dumps({'settings': {'name': 'restored', 'gone': 1}}).encode(), auth)
    check('backup restore', got == 200 and json.loads(data) == {'skipped': ['/settings/gone']} and
          call('get', '/settings/name', {}, ABSENT)[1] == 'restored', (got, data))
    call('set', '/settings/name', {}, name)

    # Deferred action: the handler parks until the reply arrives.
    got, data, _, ms = raw('POST', '/system/later')
    check('deferred reply', got == 200 and json.loads(data) == 'done' and ms >= 180, (got, data, ms))

    # Streamed subscriptions: one notification per line on a long GET.
    # A dead board raises here (unlike raw()/call(), the responses are used
    # directly), so guard the whole section and let the summary print.
    try:
        url = urllib.parse.urlsplit(base)
        subs0 = call('get', '/system/subscriptions', {}, ABSENT)[1]

        def stream(query, path='/'):
            c = http.client.HTTPConnection(url.hostname, url.port or 80, timeout=30)
            c.request('GET', url.path + path + '?' + query)
            return c, c.getresponse()

        c1, r1 = stream('sub&interval=60000&changes=false&snapshot=false')
        check('stream opens', r1.status == 200 and r1.getheader('Content-Type') == 'application/x-ndjson' and
              r1.getheader('Transfer-Encoding') == 'chunked' and r1.getheader('Access-Control-Allow-Origin') == '*',
              (r1.status, r1.getheaders()))
        call('set', '/demo/fire', {}, 5)
        line = r1.readline()
        check('stream carries events', json.loads(line) == {'op': 'event', 'path': '/demo/fired', 'body': 5}, line)
        c2, r2 = stream('sub=1&snapshot=false')
        c3, r3 = stream('sub&snapshot=false')
        body3 = r3.read()
        check('third stream -> 503 busy', r3.status == 503 and json.loads(body3)['error'] == 'busy', (r3.status, body3))
        c3.close()
        got, data, _, _ = raw('GET', '/lamp', {'sub': 'maybe'})
        check('bad sub flag -> 400', got == 400, (got, data))
        got, data, _, _ = raw('POST', '/lamp', {'sub': ''}, {'on': False})
        check('sub with POST -> 400', got == 400, (got, data))
        c2.close()
        t0 = time.time()
        line = r1.readline()  # nothing else happens: the keep-alive
        check(f'stream keep-alive ({time.time() - t0:.0f} s)', line == b'\n' and time.time() - t0 < 26, line)
        c1.close()
        time.sleep(0.5)
        check('closed streams drop their subscriptions',
              call('get', '/system/subscriptions', {}, ABSENT)[1] == subs0, subs0)
        c5, r5 = stream('sub&snapshot=false', '/nope')
        body5 = r5.read()
        check('refused stream -> ordinary error', r5.status == 404 and r5.getheader('Content-Type') == 'application/json',
              (r5.status, body5))
        c5.close()
    except (OSError, urllib.error.URLError) as e:
        check('streamed subscriptions', False, repr(e))

    # Concurrent clients.
    errors = []

    def worker(i):
        hh = Http(base)
        for j in range(10):
            code, data, _, _ = raw('GET', '/lamp', {'keys': 'brightness'}, client=hh)
            if code != 200 or json.loads(data) != {'brightness': 128}:
                errors.append((i, j, code, data))

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check('4 clients x 10 requests', not errors, errors[:3])

    times = [raw('GET', '/lamp')[3] for _ in range(20)]
    print(f'     GET /lamp latency: median {statistics.median(times):.1f} ms, max {max(times):.1f} ms')
    got, data, _, _ = raw('GET', '/system', {'keys': 'heap,minHeap'})
    print(f'     heap: {data.decode()}')

    print(f'E2E pass={sum(results)} fail={len(results) - sum(results)}')
    sys.exit(0 if all(results) else 1)


if __name__ == '__main__':
    main()
