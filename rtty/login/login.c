/*
 * login: a minimal login(1) for rtty on OpenWrt 15.05, which has none
 * (BusyBox here is built without login and su).
 *
 * rtty runs "login" on the pseudo-terminal of every web terminal it opens.
 * This asks for a user name and password, checks them against /etc/shadow
 * with crypt(), and starts that user's shell as a login shell. Three tries,
 * 3 s pause after a wrong password, 60 s to finish; accounts with an empty,
 * locked or missing password are refused (rtty's link has no TLS, so a
 * password is always required). Every attempt is logged (authpriv); a failed
 * one names the account only if it exists.
 */
#include <crypt.h>
#include <grp.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <termios.h>
#include <unistd.h>

static void timeout(int sig)
{
	(void)sig;
	static const char msg[] = "\nLogin timed out after 60 seconds.\n";
	if (write(STDOUT_FILENO, msg, sizeof(msg) - 1) < 0) {}
	_exit(1);
}

static int read_line(char *buf, size_t size, int echo)
{
	struct termios old, t;
	int have_tty = tcgetattr(STDIN_FILENO, &old) == 0;
	size_t n = 0;
	char c;

	if (!echo && have_tty) {
		t = old;
		t.c_lflag &= ~(ECHO | ECHONL);
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
	}
	while (read(STDIN_FILENO, &c, 1) == 1 && c != '\n' && c != '\r')
		if (n + 1 < size)
			buf[n++] = c;
	buf[n] = 0;
	if (!echo && have_tty) {
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
		fputs("\n", stdout);
	}
	return (int)n;
}

int main(int argc, char **argv)
{
	char host[64] = "OpenWrt", user[64], pass[128];
	const char *shell;
	struct passwd *pw;
	struct spwd *sp;
	int i;

	(void)argv;
	openlog("login", LOG_PID, LOG_AUTHPRIV);
	if (argc > 1) {		/* "login -f user" (no password) is never allowed */
		syslog(LOG_WARNING, "refused: called with options");
		fputs("login: options are not supported\n", stderr);
		return 1;
	}
	signal(SIGALRM, timeout);
	alarm(60);
	gethostname(host, sizeof(host) - 1);
	setvbuf(stdout, NULL, _IONBF, 0);

	for (i = 0; i < 3; i++) {
		const char *hash = NULL, *ok;

		printf("%s login: ", host);
		if (read_line(user, sizeof(user), 1) <= 0)
			continue;
		fputs("Password: ", stdout);
		read_line(pass, sizeof(pass), 0);

		pw = getpwnam(user);
		sp = pw ? getspnam(user) : NULL;
		if (pw)
			hash = sp ? sp->sp_pwdp : pw->pw_passwd;
		ok = hash && hash[0] && hash[0] != '*' && hash[0] != '!' && strcmp(hash, "x") ?
			crypt(pass, hash) : NULL;
		memset(pass, 0, sizeof(pass));
		if (ok && !strcmp(ok, hash)) {
			alarm(0);
			syslog(LOG_NOTICE, "%s logged in on %s", user, ttyname(STDIN_FILENO) ?: "?");
			shell = pw->pw_shell && pw->pw_shell[0] ? pw->pw_shell : "/bin/sh";
			if (initgroups(pw->pw_name, pw->pw_gid) || setgid(pw->pw_gid) || setuid(pw->pw_uid)) {
				syslog(LOG_ERR, "can't switch to %s", user);
				return 1;
			}
			if (chdir(pw->pw_dir) < 0 && chdir("/") < 0) {}
			clearenv();
			setenv("HOME", pw->pw_dir, 1);
			setenv("USER", pw->pw_name, 1);
			setenv("LOGNAME", pw->pw_name, 1);
			setenv("SHELL", shell, 1);
			setenv("TERM", "xterm", 1);
			setenv("PATH", pw->pw_uid ? "/usr/bin:/bin" : "/usr/sbin:/usr/bin:/sbin:/bin", 1);
			{
				const char *base = strrchr(shell, '/');
				char arg0[64];

				snprintf(arg0, sizeof(arg0), "-%s", base ? base + 1 : shell);
				execl(shell, arg0, (char *)NULL);
			}
			syslog(LOG_ERR, "can't run %s", shell);
			return 1;
		}
		/* Name the account only if it exists: an unknown "user name" is
		 * often a password typed into the wrong field. */
		if (pw)
			syslog(LOG_WARNING, "failed login for '%s'%s", user,
			       hash && (!hash[0] || hash[0] == '*' || hash[0] == '!') ? " (no usable password)" : "");
		else
			syslog(LOG_WARNING, "failed login for an unknown user name");
		sleep(3);
		if (pw && hash && !hash[0])
			puts("This account has no password; set one first (passwd).");
		else
			puts("Login incorrect");
	}
	return 1;
}
