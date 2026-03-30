CREATE TABLE IF NOT EXISTS users (
  id int PRIMARY KEY,
  name text NOT NULL
);

CREATE TABLE IF NOT EXISTS posts (
  id int PRIMARY KEY,
  user_id int NOT NULL REFERENCES users(id),
  title text NOT NULL
);

CREATE TABLE IF NOT EXISTS comments (
  id int PRIMARY KEY,
  post_id int NOT NULL REFERENCES posts(id),
  body text NOT NULL
);

TRUNCATE comments, posts, users RESTART IDENTITY CASCADE;

INSERT INTO users (id, name)
VALUES
  (1, 'alice'),
  (2, 'bob');

INSERT INTO posts (id, user_id, title)
VALUES
  (1, 1, 'hello'),
  (2, 1, 'world'),
  (3, 2, 'other');

INSERT INTO comments (id, post_id, body)
VALUES
  (1, 1, 'c1'),
  (2, 1, 'c2'),
  (3, 2, 'c3');
