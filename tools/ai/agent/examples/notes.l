;; SPDX-License-Identifier: GPL-3.0-or-later
;; Example Lisp plugin for the ai agent.
;;
;; Copy this file into a project as .agents/lisp/notes.l (or into
;; ~/.ai/lisp/notes.l to carry it across projects), start the agent in
;; that directory, and run /plugins: the commands below appear there.

;; /notes [file] prints a workspace file for the human; without an
;; argument it defaults to notes.txt. ai-read-file reads relative to
;; the workspace root, and split/nth/or are interpreter primitives.

(defun show-notes ()
  (ai-print (ai-read-file (or (nth 0 (split (ai-args))) "notes.txt"))))

(ai-define-command "notes" "print a workspace file (default notes.txt)"
                   #'show-notes)

;; /first <words> shows a handler reading its argument text: ai-args
;; carries everything typed after the command name.

(defun first-word ()
  (ai-print (concat "first word: " (or (nth 0 (split (ai-args))) "(none)"))))

(ai-define-command "first" "print the first word of the argument"
                   #'first-word)

;; /brief <text> records context the model sees with the next request.
;; ai-send only works inside a command handler, so plugin code that
;; runs at load time cannot inject conversation text on its own.

(defun brief ()
  (progn
    (ai-send (concat "The human ran /brief with: " (ai-args)))
    (ai-print "context recorded; it reaches the next request")))

(ai-define-command "brief" "record the argument as context" #'brief)
