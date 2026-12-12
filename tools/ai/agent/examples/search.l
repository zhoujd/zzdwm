;; SPDX-License-Identifier: GPL-3.0-or-later
;; Web search as a Lisp plugin — TODO/add-lisp-tools.md §5, the
;; curl-delegate route: curl does TLS and URL-encoding in a child the
;; approval prompt gates, and the agent itself ships no search
;; transport. TODO/add-lisp-json-bridge.md then retired the jq pipe:
;; ai-json parses the reply in the agent, read turns the printed form
;; back into Lisp data, assoc walks it, and the title/URL lines are
;; rendered in Lisp.
;;
;; Install: copy this file into .agents/lisp/ (project) or ~/.ai/lisp/
;; (user) of the workspace you run ai from. Dependencies: curl on
;; PATH, and a Brave Search API subscription key in the environment
;; (or ~/.ai/config) as AI_SEARCH_API_KEY.
;;
;; Two fronts, one handler: the model calls web_search with a query
;; (read through ai-tool-arg), a human types /search <words> (the words
;; after the command, read through ai-args). The first call asks
;; approval for the curl command; a `t` answer trusts curl for the
;; rest of the session. Model-controlled text reaches the shell only
;; through ai-shell-quote, so a query carrying `;` or `$(...)` stays
;; one curl argument.
;;
;; Testing without network: point AI_SEARCH_URL at a local server
;; returning the Brave reply shape ({"web":{"results":[{"title":...,
;; "url":...}]}}) — the handler curls wherever it says.

(defun web-search-field (result key)
  (let ((pair (assoc key result)))
    (if (and pair (cdr pair)) (cdr pair) "")))

(defun web-search-body (reply)
  ;; ai-run returns a status line ("[command completed] exit status
  ;; 0.") then the command output; every line after the first is the
  ;; reply body. JSON counts the newlines between its lines as
  ;; whitespace, so rejoining them is lossless.
  (let ((lines (cdr (split reply "\n"))) (body ""))
    (while lines
      (setq body (concat body (car lines) "\n"))
      (setq lines (cdr lines)))
    body))

(defun web-search-results (reply)
  (cdr (assoc "results"
              (cdr (assoc "web"
                          (read (ai-json (web-search-body reply))))))))

(defun web-search-lines (results)
  ;; The first five results as "title<TAB>url" lines — the shape the
  ;; jq pipe used to print, sliced in Lisp now that the whole 4 KiB
  ;; ai-run result budget carries the reply instead of jq's compaction.
  ;; nth walks the results list directly and returns nil past its
  ;; end, so the loop stops at five lines or the last result,
  ;; whichever comes first.
  (let ((out "") (i 0))
    (while (and (< i 5) (nth i results))
      (setq out (concat out
                        (web-search-field (nth i results) "title") "\t"
                        (web-search-field (nth i results) "url") "\n"))
      (setq i (+ i 1)))
    out))

(defun web-search ()
  (setq query (or (ai-tool-arg "query") (ai-args)))
  ;; equal compares strings by their contents, so a /search typed
  ;; with no words after it is caught here instead of curling a
  ;; bare q=.
  (if (or (eq query nil) (equal query ""))
      "no query given: pass a query argument or words after /search"
      (web-search-run query)))

(defun web-search-run (query)
  (let ((reply (ai-run (concat "curl -sS -G --max-time 20 "
                               (or (ai-getenv "AI_SEARCH_URL")
                                   "https://api.search.brave.com/res/v1/web/search")
                               " --data-urlencode "
                               (ai-shell-quote (concat "q=" query))
                               " -H "
                               (ai-shell-quote
                                 (concat "X-Subscription-Token: "
                                         (or (ai-getenv "AI_SEARCH_API_KEY")
                                             "")))))))
    (web-search-lines (web-search-results reply))))

(ai-define-tool "web_search" "Search the web; returns title and URL per result."
                #'web-search "query")
(ai-define-command "search" "search the web" #'web-search)
