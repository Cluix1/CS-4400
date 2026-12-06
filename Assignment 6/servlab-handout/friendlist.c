/*
 * friendlist.c - A concurrent web-based friend-graph manager.
 *
 * Based on:
 *  tiny.c - A simple, iterative HTTP/1.0 Web server that uses the 
 *      GET method to serve static and dynamic content.
 *   Tiny Web server
 *   Dave O'Hallaron
 *   Carnegie Mellon University
 */
#include "csapp.h"
#include "dictionary.h"
#include "more_string.h"

static void doit(int fd);
static dictionary_t *read_requesthdrs(rio_t *rp);
static int read_postquery(rio_t *rp, dictionary_t *headers, dictionary_t *d);
static void clienterror(int fd, const char *cause, const char *errnum, 
                        const char *shortmsg, const char *longmsg);
static void serve_request(int fd, const char *uri, dictionary_t *query);
static void serve_friends(int fd, dictionary_t *query);
static void serve_befriend(int fd, dictionary_t *query);
static void serve_unfriend(int fd, dictionary_t *query);

static void free_friend_set(void *set);
static dictionary_t *get_or_create_friends(const char *user);
static void add_friend_pair(const char *user1, const char *user2);
static void remove_friend_pair(const char *user1, const char *user2);
static char *format_friends(const char *user);
static void free_string_array(char **strs);
static int uri_path_is(const char *uri, const char *path);
static void send_text_response(int fd, const char *body);

/* Maps each user name to a dictionary representing its set of friends. */
static dictionary_t *friends_table;

int main(int argc, char **argv) {
  int listenfd, connfd;
  char hostname[MAXLINE], port[MAXLINE];
  socklen_t clientlen;
  struct sockaddr_storage clientaddr;

  /* Check command line args */
  if (argc != 2) {
    fprintf(stderr, "usage: %s <port>\n", argv[0]);
    exit(1);
  }

  friends_table = make_dictionary(COMPARE_CASE_SENS, free_friend_set);

  listenfd = Open_listenfd(argv[1]);

  /* Don't kill the server if there's an error, because
     we want to survive errors due to a client. But we
     do want to report errors. */
  exit_on_error(0);

  /* Also, don't stop on broken connections: */
  Signal(SIGPIPE, SIG_IGN);

  while (1) {
    clientlen = sizeof(clientaddr);
    connfd = Accept(listenfd, (SA *)&clientaddr, &clientlen);
    if (connfd >= 0) {
      Getnameinfo((SA *) &clientaddr, clientlen, hostname, MAXLINE, 
                  port, MAXLINE, 0);
      doit(connfd);
      Close(connfd);
    }
  }
}

/*
 * doit - handle one HTTP request/response transaction
 */
void doit(int fd) {
  char buf[MAXLINE], *method, *uri, *version;
  rio_t rio;
  dictionary_t *headers, *query;

  /* Read request line and headers */
  Rio_readinitb(&rio, fd);
  if (Rio_readlineb(&rio, buf, MAXLINE) <= 0)
    return;
  
  if (!parse_request_line(buf, &method, &uri, &version)) {
    /* parse_request_line sets outputs to static "?" on failure, so do not free */
    clienterror(fd, method, "400", "Bad Request",
                "Friendlist did not recognize the request");
    return;
  }

  if (strcasecmp(version, "HTTP/1.0")
      && strcasecmp(version, "HTTP/1.1")) {
    clienterror(fd, version, "501", "Not Implemented",
                "Friendlist does not implement that version");
  } else if (strcasecmp(method, "GET")
             && strcasecmp(method, "POST")) {
    clienterror(fd, method, "501", "Not Implemented",
                "Friendlist does not implement that method");
  } else {
    headers = read_requesthdrs(&rio);
    if (headers) {
      /* Parse all query arguments into a dictionary */
      query = make_dictionary(COMPARE_CASE_SENS, free);
      parse_uriquery(uri, query);
      if (!strcasecmp(method, "POST") && !read_postquery(&rio, headers, query)) {
        clienterror(fd, method, "400", "Bad Request",
                    "Friendlist could not read POST data");
      } else {
        serve_request(fd, uri, query);
      }

      /* Clean up */
      free_dictionary(query);
      free_dictionary(headers);
    }
  }

  /* Clean up status line */
  free(method);
  free(uri);
  free(version);
}

/*
 * read_requesthdrs - read HTTP request headers
 */
dictionary_t *read_requesthdrs(rio_t *rp) {
  char buf[MAXLINE];
  dictionary_t *d = make_dictionary(COMPARE_CASE_INSENS, free);
  ssize_t rc;

  while ((rc = Rio_readlineb(rp, buf, MAXLINE)) > 0) {
    if (!strcmp(buf, "\r\n") || !strcmp(buf, "\n"))
      return d;
    parse_header_line(buf, d);
  }

  free_dictionary(d);
  return NULL;
}

/*
 * read_postquery - read and parse URL-encoded POST body into dest
 */
int read_postquery(rio_t *rp, dictionary_t *headers, dictionary_t *dest) {
  char *len_str, *type, *buffer;
  long len;
  ssize_t n;
  
  len_str = dictionary_get(headers, "Content-Length");
  len = (len_str ? strtol(len_str, NULL, 10) : 0);
  if (len < 0)
    return 0;
  if (len == 0)
    return 1;

  buffer = malloc((size_t)len + 1);
  if (!buffer)
    return 0;

  n = Rio_readnb(rp, buffer, (size_t)len);
  if (n != len) {
    free(buffer);
    return 0;
  }
  buffer[len] = 0;

  type = dictionary_get(headers, "Content-Type");
  if (type && (!strcasecmp(type, "application/x-www-form-urlencoded")
               || !strncasecmp(type, "application/x-www-form-urlencoded;", 34))) {
    parse_query(buffer, dest);
  }

  free(buffer);
  return 1;
}

static char *ok_header(size_t len, const char *content_type) {
  char *len_str, *header;
  
  header = append_strings("HTTP/1.0 200 OK\r\n",
                          "Server: Friendlist Web Server\r\n",
                          "Connection: close\r\n",
                          "Content-length: ", len_str = to_string(len), "\r\n",
                          "Content-type: ", content_type, "\r\n\r\n",
                          NULL);
  free(len_str);

  return header;
}

static void send_text_response(int fd, const char *body) {
  size_t len = strlen(body);
  char *header = ok_header(len, "text/plain; charset=utf-8");

  Rio_writen(fd, header, strlen(header));
  free(header);
  if (len > 0)
    Rio_writen(fd, (void *)body, len);
}

static void free_friend_set(void *set) {
  free_dictionary((dictionary_t *)set);
}

static dictionary_t *get_or_create_friends(const char *user) {
  dictionary_t *set = dictionary_get(friends_table, user);
  if (!set) {
    set = make_dictionary(COMPARE_CASE_SENS, NULL);
    dictionary_set(friends_table, user, set);
  }
  return set;
}

static void add_friend_pair(const char *user1, const char *user2) {
  dictionary_t *set1, *set2;

  if (!strcmp(user1, user2))
    return;

  set1 = get_or_create_friends(user1);
  set2 = get_or_create_friends(user2);
  dictionary_set(set1, user2, NULL);
  dictionary_set(set2, user1, NULL);
}

static void remove_friend_pair(const char *user1, const char *user2) {
  dictionary_t *set1, *set2;

  if (!strcmp(user1, user2))
    return;

  set1 = dictionary_get(friends_table, user1);
  set2 = dictionary_get(friends_table, user2);

  if (set1) {
    dictionary_remove(set1, user2);
    if (dictionary_count(set1) == 0)
      dictionary_remove(friends_table, user1);
  }
  if (set2) {
    dictionary_remove(set2, user1);
    if (dictionary_count(set2) == 0)
      dictionary_remove(friends_table, user2);
  }
}

static char *format_friends(const char *user) {
  dictionary_t *set = dictionary_get(friends_table, user);
  const char **keys;
  char *body;

  if (!set)
    return strdup("");

  keys = dictionary_keys(set);
  body = join_strings(keys, '\n');
  free(keys);
  return body;
}

static void free_string_array(char **strs) {
  int i;

  if (!strs)
    return;
  for (i = 0; strs[i] != NULL; i++)
    free(strs[i]);
  free(strs);
}

static int uri_path_is(const char *uri, const char *path) {
  size_t len = strlen(path);
  return !strncmp(uri, path, len)
         && (uri[len] == '\0' || uri[len] == '?' || uri[len] == '#');
}

/*
 * serve_friends - respond with newline-separated friends of user
 */
static void serve_friends(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *body;

  if (!user) {
    clienterror(fd, "user", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  body = format_friends(user);
  send_text_response(fd, body);
  free(body);
}

/*
 * serve_befriend - symmetrically add each listed friend for user
 */
static void serve_befriend(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *friends_arg = dictionary_get(query, "friends");
  char **friends;
  char *body;
  int i;

  if (!user || !friends_arg) {
    clienterror(fd, "befriend", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  friends = split_string(friends_arg, '\n');
  for (i = 0; friends[i] != NULL; i++)
    add_friend_pair(user, friends[i]);
  free_string_array(friends);

  body = format_friends(user);
  send_text_response(fd, body);
  free(body);
}

/*
 * serve_unfriend - symmetrically remove each listed friend from user
 */
static void serve_unfriend(int fd, dictionary_t *query) {
  char *user = dictionary_get(query, "user");
  char *friends_arg = dictionary_get(query, "friends");
  char **friends;
  char *body;
  int i;

  if (!user || !friends_arg) {
    clienterror(fd, "unfriend", "400", "Bad Request",
                "Missing required parameter");
    return;
  }

  friends = split_string(friends_arg, '\n');
  for (i = 0; friends[i] != NULL; i++)
    remove_friend_pair(user, friends[i]);
  free_string_array(friends);

  body = format_friends(user);
  send_text_response(fd, body);
  free(body);
}

/*
 * serve_request - dispatch query to the requested endpoint
 */
static void serve_request(int fd, const char *uri, dictionary_t *query) {
  if (uri_path_is(uri, "/friends")) {
    serve_friends(fd, query);
  } else if (uri_path_is(uri, "/befriend")) {
    serve_befriend(fd, query);
  } else if (uri_path_is(uri, "/unfriend")) {
    serve_unfriend(fd, query);
  } else {
    clienterror(fd, uri, "404", "Not Found",
                "Friendlist did not recognize the endpoint");
  }
}

/*
 * clienterror - returns an error message to the client
 */
void clienterror(int fd, const char *cause, const char *errnum, 
                 const char *shortmsg, const char *longmsg) {
  size_t len;
  char *header, *body, *len_str;

  body = append_strings("<html><title>Friendlist Error</title>",
                        "<body bgcolor=""ffffff"">\r\n",
                        errnum, " ", shortmsg,
                        "<p>", longmsg, ": ", cause,
                        "<hr><em>Friendlist Server</em>\r\n",
                        NULL);
  len = strlen(body);

  /* Print the HTTP response */
  header = append_strings("HTTP/1.0 ", errnum, " ", shortmsg, "\r\n",
                          "Content-type: text/html; charset=utf-8\r\n",
                          "Content-length: ", len_str = to_string(len), "\r\n\r\n",
                          NULL);
  free(len_str);
  
  Rio_writen(fd, header, strlen(header));
  Rio_writen(fd, body, len);

  free(header);
  free(body);
}
