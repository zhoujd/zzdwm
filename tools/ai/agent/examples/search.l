;; Web search as a Lisp plugin — TODO/add-lisp-tools.md §5, the
;; curl-delegate route: curl does TLS and URL-encoding in a child the
;; approval prompt gates, jq compacts the reply to fit the 4 KiB tool
;; result bound, and the agent itself ships no search transport.
;;
;; Install: copy this file into .agents/lisp/ (project) or ~/.ai/lisp/
;; (user) of the workspace you run ai from. Dependencies: curl and jq
;; on PATH, and a Brave Search API subscription key in the environment
;; (or ~/.ai/config) as AI_SEARCH_API_KEY.
;;
;; Two fronts, one handler: the model calls web_search with a query
;; (read through ai-tool-arg), a human types /search <words> (the words
;; after the command, read through ai-args). The first call asks
;; approval for the curl pipeline; a `t` answer trusts curl for the
;; rest of the session. Model-controlled text reaches the shell only
;; through ai-shell-quote, so a query carrying `;` or `$(...)` stays
;; one curl argument.
;;
;; Testing without network: point AI_SEARCH_URL at a local server
;; returning the Brave reply shape ({"web":{"results":[{"title":...,
;; "url":...}]}}) — the handler curls wherever it says.

(defun web-search ()
  (setq query (or (ai-tool-arg "query") (ai-args)))
  (ai-run (concat "curl -sS -G --max-time 20 "
                  (or (ai-getenv "AI_SEARCH_URL")
                      "https://api.search.brave.com/res/v1/web/search")
                  " --data-urlencode " (ai-shell-quote (concat "q=" query))
                  " -H " (ai-shell-quote
                           (concat "X-Subscription-Token: "
                                   (or (ai-getenv "AI_SEARCH_API_KEY") "")))
                  " | jq -r '.web.results[:5][] | \"\\(.title)\\t\\(.url)\"'")))

(ai-define-tool "web_search" "Search the web; returns title and URL per result."
                #'web-search "query")
(ai-define-command "search" "search the web" #'web-search)
